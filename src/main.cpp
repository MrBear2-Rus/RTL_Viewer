// rtlviewer — standalone RTL schematic viewer (C++ / wxWidgets)
//
// Pipeline:  pick a .v  ->  run SigFlow's bundled yosys (read_verilog; hierarchy;
//            proc; opt; write_json)  ->  parse the JSON  ->  classify / rank /
//            barycenter-order  ->  orthogonal routing  ->  draw with
//            wxGraphicsContext (antialiased, GPU-friendly geometry).
//
// Why yosys and not Quartus: the yosys netlist keeps submodules (hierarchy
// boxes), groups buses in netnames[], and after `proc; opt` is exactly the RTL
// granularity a schematic viewer wants.  See docs/quartus-rtl-viewer/README.md.
//
// Headless mode (used by CI / verification):
//     rtlviewer.exe --render input.v output.png
//
#include <wx/wx.h>
#include <wx/graphics.h>
#include <wx/filename.h>
#include <wx/listctrl.h>
#include <wx/stdpaths.h>
#include <wx/arrstr.h>
#include <wx/utils.h>
#include <wx/textfile.h>
#include <wx/splitter.h>
#include <wx/notebook.h>
#include <wx/treectrl.h>
#include <wx/textdlg.h>
#include <wx/dcbuffer.h>
#include <wx/stattext.h>
#include <wx/timer.h>
#include <wx/process.h>
#include <wx/cmdline.h>

#include "sg_library_panel.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <chrono>
#include <optional>

#include "source_map.h"
#include "atomic_replace.h"
#include "transaction.h"
#include "nlohmann/json.hpp"
#if defined(RTLVIEWER_ENABLE_WORKBENCH)
#include "RtlWorkbenchPanel.h"
#include "eda-rtl-project/RtlProjectService.h"
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;


// Single-graph page (tools/graph-edit + src/sg_editor*.cpp): the GUI is a view
// over the Python graph-edit core, so this TU only declares the factory.
wxFrame* CreateSingleGraphFrame(const wxString& projectPath, const wxString& workDir,
                                const wxString& probePath);

// The same page as an embeddable panel, so the main window can host the editable
// single graph in its RTL tab instead of opening a second window.
wxWindow* CreateSingleGraphView(wxWindow* parent, const wxString& projectPath,
                                const wxString& workDir, const wxString& probePath);
void SingleGraphOpenModule(wxWindow* view, const std::string& moduleName);
void SingleGraphOpenClusterForCellType(wxWindow* view, const std::string& cellType);

static void TraceUi(const std::string& message) {
    const char* path = std::getenv("SIGFLOW_DEBUG_LOG");
    if (!path || !*path) return;
    std::ofstream out(path, std::ios::app);
    out << message << "\n";
}

// ---------------------------------------------------------------- palette
static const wxColour kBg(255, 255, 255);
static const wxColour kWire(70, 70, 70);
static const wxColour kBus(40, 40, 40);
static const wxColour kText(20, 20, 20);
static const wxColour kLabel(140, 40, 140);
static const wxColour kHierFill(150, 220, 150), kHierEdge(90, 150, 80);
static const wxColour kCombFill(228, 236, 250), kCombEdge(130, 150, 190);
static const wxColour kRegFill(150, 150, 220), kRegEdge(90, 90, 160);
static const wxColour kPortFill(248, 248, 248), kPortEdge(90, 90, 90);
static const wxColour kSelColour(230, 126, 34);   // selected node outline
static const wxColour kRelColour(243, 176, 90);   // fan-in / fan-out halo
static const wxColour kWireHot(230, 126, 34);     // edges touching the selection

// ---------------------------------------------------------------- model
enum class Kind { InPort, OutPort, Reg, Comb, Hier };

struct Pin {
    std::string id;      // pin name used for routing
    std::string net;     // label
    int bit = 0;
};

struct Node {
    std::string id;
    std::string type;
    std::string name;
    std::string src;      // source location from yosys, e.g. "probe.v:32.5-35.8"
    std::string subject;  // "module|kind|name"，与 rtl-sync SourceMap 的身份对齐
    Kind kind = Kind::Hier;
    int width = 1;
    std::vector<Pin> ins, outs;
    int rank = 0;
    int order = 0;
    double x = 0, y = 0, w = 90, h = 44;
    double bary = 0;
};

struct Edge {
    int src = -1, dst = -1;
    std::string net;
    int width = 1;
    std::string bitkey;   // module#bit（与 rtl-sync 的位级索引用同一命名空间）
    std::string signal;   // 该位所属网名（netnames）
    int bit = -1;         // 位下标（多比特时为 bit-select）
    int signalWidth = 1;
    std::string srcPin, dstPin;
    std::vector<wxPoint2DDouble> pts;
};

/// 从 SignalRef 生成合法 Verilog 引用：单比特 y[2]，整信号 y。
static std::string RenderSignalRef(const Edge& e) {
    if (e.signal.empty()) return "";
    if (e.signalWidth <= 1 || e.bit < 0) return e.signal;
    return e.signal + "[" + std::to_string(e.bit) + "]";
}

struct Design {
    std::string name;
    std::string full_name;   // 未缩写模块名（$paramod\…），用于和 netlist/映射对齐
    std::vector<Node> nodes;
    std::vector<Edge> edges;
    int columns = 0;
    double width = 0, height = 0;
};

// ---------------------------------------------------------------- yosys
static std::string FindYosys() {
    if (const char* env = std::getenv("SIGFLOW_YOSYS")) {
        if (*env && fs::exists(env)) return env;
    }
    std::vector<fs::path> candidates;
    wxFileName exe(wxStandardPaths::Get().GetExecutablePath());
    fs::path exeDir(exe.GetPath().ToStdString());
    // build-local/rtlviewer.exe  ->  repo/external/...   (one level up)
    candidates.push_back(exeDir / "yosys.exe");
    candidates.push_back(exeDir / ".." / "external" / "fpga-tools" / "runtime" / "yosys" / "bin" / "yosys.exe");
    candidates.push_back(exeDir / ".." / ".." / "external" / "fpga-tools" / "runtime" / "yosys" / "bin" / "yosys.exe");
    candidates.push_back(exeDir / ".." / ".." / ".." / "external" / "fpga-tools" / "runtime" / "yosys" / "bin" / "yosys.exe");
    candidates.push_back(fs::current_path() / "external" / "fpga-tools" / "runtime" / "yosys" / "bin" / "yosys.exe");
    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::exists(c, ec)) return fs::weakly_canonical(c, ec).string();
    }
    return "yosys.exe";   // last resort: PATH
}

static fs::path FindRtlEngine() {
    wxFileName exe(wxStandardPaths::Get().GetExecutablePath());
    const fs::path dir = fs::u8path(exe.GetPath().ToStdString());
#ifdef _WIN32
    const char* name = "rtl-engine.exe";
#else
    const char* name = "rtl-engine";
#endif
    std::vector<fs::path> paths;
    if (const char* env = std::getenv("RTL_ENGINE")) if (*env) paths.emplace_back(env);
    paths.push_back(dir / name);
    paths.push_back(dir / "rtl-engine" / name);
    paths.push_back(fs::current_path() / "build-local" / "rtl-engine" / name);
    for (const auto& path : paths) if (fs::exists(path)) return path;
    return {};
}

/// Run yosys on one Verilog file and return the JSON text ("" on failure).
/// mode: 0 = RTL (proc; opt), 1 = FSM ($fsm, no mapping), 2 = technology map
/// (device primitives via synth_gowin).
/// 每次综合使用独立临时目录：并发/重复运行不再共用固定文件名。
static std::string SynthesizeToJson(const std::string& verilogPath, const std::string& top,
                                    std::string* logOut, bool fsm = false, bool techmap = false,
                                    std::string* kiss2Path = nullptr,
                                    const std::vector<std::string>& extraSources = {},
                                    const std::vector<std::string>& projectIncludes = {},
                                    const std::vector<std::string>& projectDefines = {},
                                    std::vector<std::pair<std::string, std::string>>* includedSources = nullptr) {
    const std::string yosys = FindYosys();
    static int runCounter = 0;
    fs::path tmpDir = fs::temp_directory_path() /
                      ("rtlviewer-" + std::to_string(wxGetProcessId()) + "-" +
                       std::to_string(++runCounter));
    std::error_code mkec;
    fs::create_directories(tmpDir, mkec);
    fs::path script = tmpDir / "synth.ys";
    fs::path outJson = tmpDir / "netlist.json";
    if (!fsm && !techmap) {
        sigflow::sync::SourceSet sourceBefore;
        auto sourcePaths = extraSources;
        sourcePaths.insert(sourcePaths.begin(), verilogPath);
        for (const auto& source : sourcePaths) {
            std::string error;
            auto snapshot = sigflow::sync::Snapshot::Load(source, &error);
            if (!error.empty()) { if (logOut) *logOut = error; return ""; }
            sourceBefore.Add(std::move(snapshot));
        }
        const fs::path engine = FindRtlEngine();
        if (engine.empty()) { if (logOut) *logOut = "rtl-engine executable not found"; return ""; }
        auto quoted = [](const std::string& value) {
            wxString text = wxString::FromUTF8(value);
            text.Replace("\"", "\\\"");
            return "\"" + text + "\"";
        };
        wxString cmd = quoted(engine.string()) + " --project " + quoted(outJson.string());
        const fs::path depsFile = tmpDir / "dependencies.json";
        cmd += " --dependencies " + quoted(depsFile.string());
        cmd += " --source " + quoted(verilogPath);
        for (const auto& extra : extraSources) cmd += " --source " + quoted(extra);
        std::set<std::string> includeDirs;
        for (const auto& source : sourcePaths) {
            auto dir = fs::u8path(source).parent_path();
            if (!dir.empty()) includeDirs.insert(wxString(dir.wstring()).ToStdString(wxConvUTF8));
        }
        for (const auto& dir : projectIncludes) includeDirs.insert(dir);
        for (const auto& dir : includeDirs) cmd += " --include " + quoted(dir);
        for (const auto& define : projectDefines) cmd += " --define " + quoted(define);
        if (!top.empty()) cmd += " --top " + quoted(top);
        wxArrayString output, errors;
        const int code = wxExecute(cmd, output, errors, wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE);
        if (logOut) {
            logOut->clear();
            for (const auto& line : output) *logOut += line.ToStdString(wxConvUTF8) + "\n";
            for (const auto& line : errors) *logOut += line.ToStdString(wxConvUTF8) + "\n";
        }
        if (code != 0) return "";
        std::ifstream depsInput(depsFile, std::ios::binary);
        json deps = json::parse(depsInput, nullptr, false);
        if (!deps.is_array()) { if (logOut) *logOut = "Invalid include manifest"; return ""; }
        std::vector<std::pair<std::string, std::string>> includesRead;
        for (const auto& dep : deps) {
            if (!dep.is_object() || !dep.contains("path") || !dep["path"].is_string() ||
                !dep.contains("contents") || !dep["contents"].is_string()) {
                if (logOut) *logOut = "Invalid include manifest entry";
                return "";
            }
            const auto name = dep["path"].get<std::string>();
            std::ifstream includeFile(fs::u8path(name));
            std::ostringstream contents;
            contents << includeFile.rdbuf();
            if (!includeFile || contents.str() != dep["contents"].get<std::string>()) {
                if (logOut) *logOut = "Include changed while building: " + name;
                return "";
            }
            includesRead.emplace_back(name, dep["contents"].get<std::string>());
        }
        sigflow::sync::SourceSet sourceAfter;
        for (const auto& source : sourcePaths) {
            std::string error;
            auto snapshot = sigflow::sync::Snapshot::Load(source, &error);
            if (!error.empty()) { if (logOut) *logOut = error; return ""; }
            sourceAfter.Add(std::move(snapshot));
        }
        if (sigflow::sync::SignatureOf(sourceBefore) != sigflow::sync::SignatureOf(sourceAfter)) {
            if (logOut) *logOut = "Source changed while building; retry";
            return "";
        }
        if (includedSources) *includedSources = std::move(includesRead);
        std::ifstream input(outJson, std::ios::binary);
        if (!input) return "";
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
    if (fsm && kiss2Path != nullptr && kiss2Path->empty())
        *kiss2Path = (tmpDir / "fsm.kiss2").generic_string();

    // 顶层模块：显式给了就用；没给则交给 yosys 自动判定。
    const bool auto_top = top.empty();
    const fs::path engine = FindRtlEngine();
    std::error_code yosysEc;
    const bool hasExternalYosys = !yosys.empty() && yosys != "yosys.exe" && fs::exists(fs::u8path(yosys), yosysEc);
    const bool useEmbeddedEngine = !engine.empty() && (fsm || !techmap || !hasExternalYosys);

    // Stage sources into ASCII temp paths so Yosys script `read_verilog` succeeds even on Chinese directories.
    auto stageSource = [&](const std::string& rawUtf8, int idx) -> std::string {
        fs::path srcPath;
        try { srcPath = fs::u8path(rawUtf8); } catch (...) { srcPath = fs::path(rawUtf8); }
        std::string ext = srcPath.extension().string();
        if (ext.empty()) ext = ".v";
        const fs::path staged = tmpDir / ("src_" + std::to_string(idx) + ext);
        std::ifstream in(srcPath, std::ios::binary);
        if (!in) in.open(rawUtf8, std::ios::binary);
        if (!in) return rawUtf8;
        std::ofstream out(staged, std::ios::binary);
        out << in.rdbuf();
        return staged.generic_string();
    };

    std::ofstream scriptFile(script, std::ios::binary);
    std::set<std::string> includeDirs;
    auto addDir = [&](const std::string& file) {
        fs::path p;
        try { p = fs::u8path(file); } catch (...) { p = fs::path(file); }
        const fs::path dir = p.parent_path();
        if (!dir.empty()) includeDirs.insert(wxString(dir.wstring()).ToStdString(wxConvUTF8));
    };
    addDir(verilogPath);
    for (const auto& extra : extraSources) addDir(extra);
    for (const auto& dir : projectIncludes) includeDirs.insert(dir);
    for (const auto& dir : includeDirs)
        scriptFile << "verilog_defaults -add -I\"" << dir << "\"\n";
    for (const auto& define : projectDefines)
        scriptFile << "verilog_defaults -add -D" << define << "\n";

    int stageIdx = 0;
    const bool isSv = verilogPath.size() >= 3 &&
                      (verilogPath.substr(verilogPath.size() - 3) == ".sv" ||
                       verilogPath.substr(verilogPath.size() - 3) == ".SV");
    const std::string readCmd = isSv ? "read_verilog -sv \"" : "read_verilog \"";
    scriptFile << readCmd << stageSource(verilogPath, stageIdx++) << "\"\n";
    for (const auto& extra : extraSources)
        scriptFile << readCmd << stageSource(extra, stageIdx++) << "\"\n";

    if (!auto_top) scriptFile << "hierarchy -top " << top << "\n";
    else if (!techmap || useEmbeddedEngine) scriptFile << "hierarchy -auto-top\n";

    if (techmap) {
        if (!useEmbeddedEngine) {
            scriptFile << "synth_gowin" << (auto_top ? "" : " -top " + top) << "\n";
        } else {
            // Standalone fallback via embedded rtl-engine when external Gowin Yosys share is absent:
            scriptFile << "proc\nopt\nmemory\nsimplemap\nopt_clean\n";
        }
    } else if (fsm) {
        scriptFile << "proc\nopt_expr\nopt_clean\nfsm_detect\nfsm_extract\n";
        scriptFile << "fsm_export -o " << (kiss2Path ? *kiss2Path : std::string()) << "\n";
    } else {
        scriptFile << "proc\nopt\n";
    }
    scriptFile << "write_json \"" << outJson.generic_string() << "\"\n";
    scriptFile.close();

    wxString cmd;
    if (useEmbeddedEngine) {
        cmd = "\"" + wxString(engine.wstring()) + "\" --script \"" + wxString(script.wstring()) + "\"";
    } else {
        cmd = wxString::FromUTF8("\"" + yosys + "\" -q -s \"" + script.string() + "\"");
    }
    wxArrayString output, errors;
    const int code = wxExecute(cmd, output, errors, wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE);
    std::string log;
    for (const auto& line : output) log += line.ToStdString(wxConvUTF8) + "\n";
    for (const auto& line : errors) log += line.ToStdString(wxConvUTF8) + "\n";
    if (logOut) *logOut = log;
    if (code != 0) return "";

    std::ifstream in(outJson);
    if (!in) return "";
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// ---------------------------------------------------------------- source set
/// 从 netlist 的 src 属性 + 显式文件收集源文件（相对主文件目录解析）。
/// 找不到的文件直接跳过：它会在 Map 里表现为 path_mismatch，而不是被猜出来。
static sigflow::sync::SourceSet CollectSources(const json& netlist, const std::string& basePath,
                                               const std::vector<std::string>& extras) {
    sigflow::sync::SourceSet set;
    std::set<std::string> seen;
    auto toFsPath = [](const std::string& p) -> fs::path {
        try {
            return fs::u8path(p);
        } catch (...) {
            return fs::path(p);
        }
    };
    const fs::path base = toFsPath(basePath).parent_path();
    auto addPath = [&](const std::string& raw) {
        if (raw.empty()) return;
        std::error_code ec;
        const fs::path candidate = toFsPath(raw);
        std::vector<fs::path> tries{candidate};
        if (candidate.is_relative()) tries.push_back(base / candidate);
        for (const auto& path : tries) {
            if (!fs::exists(path, ec) || !fs::is_regular_file(path, ec)) continue;
            std::string err;
            sigflow::sync::Snapshot snap = sigflow::sync::Snapshot::Load(
                wxString(path.wstring()).ToStdString(wxConvUTF8), &err);
            if (!err.empty()) continue;
            if (!seen.insert(snap.norm).second) return;
            set.Add(std::move(snap));
            return;
        }
    };
    auto addSrc = [&](const std::string& raw) {
        for (const auto& loc : sigflow::sync::ParseSrcAttribute(raw))
            if (!loc.path.empty()) addPath(loc.path);
    };
    addPath(basePath);
    for (const auto& extra : extras) addPath(extra);
    try {
        const json& modules = netlist.at("modules");
        for (auto mit = modules.begin(); mit != modules.end(); ++mit) {
            const json& mod = mit.value();
            if (mod.contains("attributes")) addSrc(mod["attributes"].value("src", ""));
            if (mod.contains("cells") && mod["cells"].is_object()) {
                for (auto cit = mod["cells"].begin(); cit != mod["cells"].end(); ++cit) {
                    const json& cell = cit.value();
                    if (!cell.contains("attributes")) continue;
                    addSrc(cell["attributes"].value("src", ""));
                    if (cell.value("type", "") == "$scopeinfo")
                        addSrc(cell["attributes"].value("cell_src", ""));
                }
            }
            if (mod.contains("netnames") && mod["netnames"].is_object()) {
                for (auto nit = mod["netnames"].begin(); nit != mod["netnames"].end(); ++nit) {
                    const json& net = nit.value();
                    if (net.contains("attributes")) addSrc(net["attributes"].value("src", ""));
                }
            }
        }
    } catch (const std::exception&) {
    }
    return set;
}

// ---------------------------------------------------------------- parse
static Kind Classify(const json& cell, bool isSubmodule) {
    if (isSubmodule) return Kind::Hier;
    const std::string type = cell.value("type", "");
    if (type.rfind("$dff", 0) == 0 || type.rfind("$adff", 0) == 0 ||
        type.rfind("$sdff", 0) == 0 || type.rfind("$_DFF", 0) == 0 ||
        type.rfind("$_SDFF", 0) == 0 || type.rfind("$_DLATCH", 0) == 0 ||
        type.find("$latch") != std::string::npos)
        return Kind::Reg;
    return Kind::Comb;
}

/// `$paramod\counter\W=...` -> `counter` (display only)
static std::string ShortModuleName(const std::string& n) {
    if (n.rfind("$paramod", 0) == 0) {
        const size_t a = n.find('\\');
        if (a != std::string::npos) {
            const size_t b = n.find('\\', a + 1);
            return n.substr(a + 1, (b == std::string::npos ? n.size() : b) - a - 1);
        }
    }
    return n;
}

/// Build the schematic for one module.  `moduleName` empty => auto-detect the top
/// module (the one no other module instantiates); a non-empty name enables the
/// hierarchy drill-down (double-click a green box to enter its module).
/// `techmap` switches classification to device primitives (LUT/DFF/ALU/MUX/IO).
static Design BuildDesign(const json& root, const std::string& moduleName = "",
                          bool techmap = false) {
    Design design;
    const json& modules = root.at("modules");
    std::string top = moduleName;
    if (!top.empty() && !modules.contains(top)) {
        // Parameterised submodules are renamed by yosys to
        //   $paramod\counter\W=s32'00000000000000000000000000000100
        // so accept a short name that appears inside the derived name.
        for (auto it = modules.begin(); it != modules.end(); ++it) {
            if (it.key().find(top) != std::string::npos) { top = it.key(); break; }
        }
    }
    if (top.empty() || !modules.contains(top)) {
        top.clear();
        if (techmap) {
            // synth_gowin also emits the primitive library (pure $specify* cells);
            // the design module is the one with real cells.
            for (auto it = modules.begin(); it != modules.end(); ++it) {
                const json cells = it.value().value("cells", json::object());
                if (cells.empty()) continue;
                bool real = false;
                for (auto c = cells.begin(); c != cells.end(); ++c) {
                    const std::string t = c.value().value("type", "");
                    if (t != "$specify2" && t != "$specify3" && t != "$specrule" && t != "$scopeinfo") {
                        real = true;
                        break;
                    }
                }
                if (real) { top = it.key(); break; }
            }
        }
        if (top.empty()) {
            std::set<std::string> instantiated;
            for (auto it = modules.begin(); it != modules.end(); ++it) {
                // bind to a local: iterating begin()/end() of two different
                // temporaries is UB (this crashed the first build).
                const json cells = it.value().value("cells", json::object());
                for (auto c = cells.begin(); c != cells.end(); ++c) {
                    const std::string t = c.value().value("type", "");
                    if (modules.contains(t)) instantiated.insert(t);
                }
            }
            for (auto it = modules.begin(); it != modules.end(); ++it) {
                if (!instantiated.count(it.key())) { top = it.key(); break; }
            }
        }
        if (top.empty()) top = modules.begin().key();
    }
    design.name = ShortModuleName(top);
    design.full_name = top;
    const json& module = modules.at(top);

    std::map<std::string, int> nodeIndex;
    auto addNode = [&](const std::string& id, const std::string& type, const std::string& name,
                       Kind kind, int width) -> int {
        Node n;
        n.id = id; n.type = type; n.name = name; n.kind = kind; n.width = width;
        design.nodes.push_back(n);
        nodeIndex[id] = static_cast<int>(design.nodes.size()) - 1;
        return nodeIndex[id];
    };

    // bit id -> (node index, pin id)
    std::map<std::string, std::pair<int, std::string>> bitOwner;

    if (module.contains("ports")) {
        for (auto it = module["ports"].begin(); it != module["ports"].end(); ++it) {
            const std::string dir = it.value().value("direction", "input");
            const json bits = it.value().value("bits", json::array());
            Kind kind = dir == "input" ? Kind::InPort : (dir == "output" ? Kind::OutPort : Kind::Hier);
            const int idx = addNode("port:" + it.key(), "PORT", it.key(), kind,
                                    std::max<int>(1, static_cast<int>(bits.size())));
            design.nodes[idx].subject = top + "|port|" + it.key();
            if (dir == "input") {
                design.nodes[idx].outs.push_back({"O", it.key(), 0});
                for (const auto& bit : bits) bitOwner[bit.dump()] = {idx, "O"};
            } else if (dir == "output") {
                design.nodes[idx].ins.push_back({"I", it.key(), 0});
            }
        }
    }

    if (module.contains("cells")) {
        for (auto it = module["cells"].begin(); it != module["cells"].end(); ++it) {
            const json& cell = it.value();
            const std::string type = cell.value("type", "?");
            if (type == "$scopeinfo" || type.rfind("$specify", 0) == 0 || type == "$specrule")
                continue;   // yosys bookkeeping / primitive-library timing, not logic
            const bool isSub = modules.contains(type);
            // In a technology-mapped netlist the primitives are *submodules* in the
            // JSON (ALU, LUT4, DFFC, ... come from the device library), so they must
            // not be treated as hierarchy boxes.
            const bool primitive =
                techmap && (type.rfind("LUT", 0) == 0 || type.rfind("DFF", 0) == 0 ||
                            type.rfind("ALU", 0) == 0 || type.rfind("MUX2", 0) == 0 ||
                            type == "IBUF" || type == "OBUF" || type == "TBUF" || type == "IOBUF");
            const Kind kind = primitive ? (type.rfind("DFF", 0) == 0 ? Kind::Reg : Kind::Comb)
                                        : Classify(cell, isSub);
            json dirs = cell.value("port_directions", json::object());
            json conns = cell.value("connections", json::object());

            std::string label = it.key();
            int width = 1;
            if (primitive) {
                // `done_a_LUT4_F` -> `done_a`; fall back to the primitive type.
                size_t cut = label.find("_" + type);
                label = (cut == std::string::npos) ? type : label.substr(0, cut);
                if (label.empty()) label = type;
            } else {
                for (auto c = conns.begin(); c != conns.end(); ++c) {
                    if (dirs.value(c.key(), "") != "output") continue;
                    const json bits = c.value();
                    width = std::max<int>(width, static_cast<int>(bits.size()));
                    if (module.contains("netnames")) {
                        for (auto nn = module["netnames"].begin(); nn != module["netnames"].end(); ++nn) {
                            // yosys writes hide_name as 0/1 (number), not a boolean —
                            // reading it as bool throws json type_error.302.
                            if (nn.value().value("bits", json::array()) == bits &&
                                nn.value().value("hide_name", 0) == 0) {
                                label = nn.key();
                                break;
                            }
                        }
                    }
                    break;
                }
                // fallback: yosys auto-names like $add$E:\...\probe.v:10$11 are
                // unreadable, so show the operator plus an index instead.
                if (label.empty() || label[0] == '$' || label[0] == '\\') {
                    std::string op = type;
                    if (!op.empty() && op[0] == '$') op = op.substr(1);
                    static int autoIndex = 0;
                    label = op + std::to_string(autoIndex++);
                }
            }
            const int idx = addNode("cell:" + it.key(), type, label, kind, width);
            design.nodes[idx].subject = top + "|cell|" + it.key();
            design.nodes[idx].src = cell.value("attributes", json::object()).value("src", "");
            for (auto c = conns.begin(); c != conns.end(); ++c) {
                const bool isOut = dirs.value(c.key(), "") == "output";
                const json bits = c.value();
                const std::string portName = c.key();
                const int portWidth = std::max<int>(1, static_cast<int>(bits.size()));
                const std::string pinLabel = portWidth > 1
                    ? portName + "[" + std::to_string(portWidth) + "]"
                    : portName;
                if (isOut) {
                    design.nodes[idx].outs.push_back({portName, pinLabel, portWidth});
                    for (size_t i = 0; i < bits.size(); ++i) {
                        bitOwner[bits[i].dump()] = {idx, portName};
                    }
                } else {
                    design.nodes[idx].ins.push_back({portName, pinLabel, portWidth});
                }
            }
        }
    }

    std::map<std::string, std::pair<std::string, int>> bitSignal;
    std::map<std::string, int> bitSignalWidth;
    if (module.contains("netnames")) {
        for (auto it = module["netnames"].begin(); it != module["netnames"].end(); ++it) {
            const json bits = it.value().value("bits", json::array());
            for (size_t i = 0; i < bits.size(); ++i) {
                bitSignal[bits[i].dump()] = {it.key(), static_cast<int>(i)};
                bitSignalWidth[bits[i].dump()] = static_cast<int>(bits.size());
            }
        }
    }

    // edges: collapse multi-bit connections between the same (src, srcPin) -> (dst, dstPin) into one bus edge
    std::set<std::tuple<int, std::string, int, std::string>> seenEdges;
    if (module.contains("cells")) {
        for (auto it = module["cells"].begin(); it != module["cells"].end(); ++it) {
            const json& cell = it.value();
            json dirs = cell.value("port_directions", json::object());
            json conns = cell.value("connections", json::object());
            const int dst = nodeIndex["cell:" + it.key()];
            for (auto c = conns.begin(); c != conns.end(); ++c) {
                if (dirs.value(c.key(), "") == "output") continue;
                const json bits = c.value();
                for (size_t i = 0; i < bits.size(); ++i) {
                    auto owner = bitOwner.find(bits[i].dump());
                    if (owner == bitOwner.end()) continue;
                    const auto key = std::make_tuple(owner->second.first, owner->second.second, dst, std::string(c.key()));
                    if (!seenEdges.insert(key).second) continue;
                    Edge e;
                    e.src = owner->second.first;
                    e.dst = dst;
                    e.net = bits.size() > 1
                        ? std::string(c.key()) + "[" + std::to_string(bits.size()) + "]"
                        : std::string(c.key());
                    e.width = std::max<int>(static_cast<int>(bits.size()),
                                            std::max(design.nodes[e.src].width, design.nodes[dst].width));
                    e.bitkey = top + "#" + bits[i].dump();
                    e.srcPin = owner->second.second;
                    e.dstPin = c.key();
                    auto signal = bitSignal.find(bits[i].dump());
                    if (signal != bitSignal.end()) {
                        e.signal = signal->second.first;
                        e.bit = signal->second.second;
                        e.signalWidth = bitSignalWidth[bits[i].dump()];
                    }
                    design.edges.push_back(e);
                }
            }
        }
    }
    if (module.contains("ports")) {
        for (auto it = module["ports"].begin(); it != module["ports"].end(); ++it) {
            if (it.value().value("direction", "") != "output") continue;
            const int dst = nodeIndex["port:" + it.key()];
            const json portBits = it.value().value("bits", json::array());
            for (size_t i = 0; i < portBits.size(); ++i) {
                const auto& bit = portBits[i];
                auto owner = bitOwner.find(bit.dump());
                if (owner == bitOwner.end()) continue;
                const auto key = std::make_tuple(owner->second.first, owner->second.second, dst, std::string(it.key()));
                if (!seenEdges.insert(key).second) continue;
                Edge e;
                e.src = owner->second.first;
                e.dst = dst;
                e.width = std::max<int>(static_cast<int>(portBits.size()),
                                        std::max(design.nodes[e.src].width, design.nodes[dst].width));
                e.bitkey = top + "#" + bit.dump();
                e.srcPin = owner->second.second;
                e.dstPin = it.key();
                e.bit = static_cast<int>(i);
                e.signalWidth = static_cast<int>(portBits.size());
                auto signal = bitSignal.find(bit.dump());
                e.signal = signal != bitSignal.end() ? signal->second.first : it.key();
                design.edges.push_back(e);
            }
        }
    }
    return design;
}


struct SeirOrigin {
    std::string file;
    int start = 0;
    int end = 0;
    std::string semantic;   // first derivedFrom ID (expression for operator nodes)
};

static Design BuildSeirDesign(const json& view,
                              std::map<std::string, SeirOrigin>* origins) {
    Design design;
    design.name = view.value("module", "SEIR");
    design.full_name = design.name;
    std::map<std::string, int> index;
    for (const auto& item : view.value("nodes", json::array())) {
        Node node;
        node.id = item.value("id", std::string());
        node.type = item.value("kind", std::string());
        node.name = item.value("name", std::string());
        node.width = item.value("width", 1);
        const std::string kind = item.value("kind", std::string());
        node.kind = kind == "input" ? Kind::InPort :
                    (kind == "output" ? Kind::OutPort : Kind::Comb);
        node.subject = "seir|" + node.id;
        if (item.contains("origin") && item["origin"].is_object()) {
            const auto& origin = item["origin"];
            SeirOrigin record{origin.value("source", std::string()),
                              origin.value("start", 0), origin.value("end", 0)};
            if (item.contains("derivedFrom") && item["derivedFrom"].is_array() &&
                !item["derivedFrom"].empty())
                record.semantic = item["derivedFrom"][0].get<std::string>();
            if (origins) (*origins)[node.subject] = record;
            node.src = record.file + ":" + std::to_string(record.start) + "-" +
                       std::to_string(record.end);
        }
        index[node.id] = static_cast<int>(design.nodes.size());
        design.nodes.push_back(std::move(node));
    }
    auto addPin = [&](int nodeIndex, const std::string& pin, bool output) {
        if (nodeIndex < 0 || nodeIndex >= static_cast<int>(design.nodes.size())) return;
        auto& pins = output ? design.nodes[nodeIndex].outs : design.nodes[nodeIndex].ins;
        for (const auto& existing : pins)
            if (existing.id == pin) return;
        Pin value;
        value.id = pin;
        value.net = pin;
        value.bit = 0;
        pins.push_back(value);
    };
    for (const auto& item : view.value("edges", json::array())) {
        const auto src = index.find(item.value("src", std::string()));
        const auto dst = index.find(item.value("dst", std::string()));
        if (src == index.end() || dst == index.end()) continue;
        Edge edge;
        edge.src = src->second;
        edge.dst = dst->second;
        edge.width = item.value("width", 1);
        edge.srcPin = item.value("srcPin", "out");
        edge.dstPin = item.value("dstPin", "in");
        edge.net = design.nodes[edge.src].name + " -> " + design.nodes[edge.dst].name;
        edge.bitkey = "seir:" + item.value("id", std::string());
        addPin(edge.src, edge.srcPin, true);
        addPin(edge.dst, edge.dstPin, false);
        design.edges.push_back(std::move(edge));
    }
    return design;
}

// ---------------------------------------------------------------- layout
static void RankDesign(Design& d) {
    std::vector<std::set<int>> preds(d.nodes.size());
    for (const auto& e : d.edges) {
        if (e.src != e.dst) preds[e.dst].insert(e.src);
    }
    std::vector<int> rank(d.nodes.size(), -1);
    std::function<int(int, std::set<int>&)> visit = [&](int i, std::set<int>& seen) -> int {
        if (rank[i] >= 0) return rank[i];
        if (seen.count(i)) return 0;
        seen.insert(i);
        int value = 0;
        for (int p : preds[i]) value = std::max(value, visit(p, seen) + 1);
        seen.erase(i);
        rank[i] = value;
        return value;
    };
    for (size_t i = 0; i < d.nodes.size(); ++i) {
        std::set<int> seen;
        visit(static_cast<int>(i), seen);
    }
    int midMax = 0;
    for (size_t i = 0; i < d.nodes.size(); ++i) {
        if (d.nodes[i].kind != Kind::InPort && d.nodes[i].kind != Kind::OutPort)
            midMax = std::max(midMax, rank[i]);
    }
    for (size_t i = 0; i < d.nodes.size(); ++i) {
        if (d.nodes[i].kind == Kind::InPort) rank[i] = 0;
        else if (d.nodes[i].kind == Kind::OutPort) rank[i] = midMax + 1;
        d.nodes[i].rank = rank[i];
    }
    d.columns = midMax + 2;
}

static void OrderColumns(Design& d) {
    std::map<int, std::vector<int>> cols;
    for (size_t i = 0; i < d.nodes.size(); ++i) cols[d.nodes[i].rank].push_back(static_cast<int>(i));

    std::vector<std::vector<int>> succ(d.nodes.size()), pred(d.nodes.size());
    for (const auto& e : d.edges) {
        if (e.src == e.dst) continue;
        succ[e.src].push_back(e.dst);
        pred[e.dst].push_back(e.src);
    }
    std::vector<int> index(d.nodes.size(), 0);
    for (int sweep = 0; sweep < 8; ++sweep) {
        for (auto& [rank, col] : cols) {
            for (size_t i = 0; i < col.size(); ++i) index[col[i]] = static_cast<int>(i);
            for (int id : col) {
                std::vector<int> neigh = pred[id];
                if (neigh.empty()) neigh = succ[id];
                double sum = 0; int count = 0;
                for (int n : neigh) { sum += index[n]; ++count; }
                d.nodes[id].bary = count ? sum / count : 1e9;
            }
            std::stable_sort(col.begin(), col.end(), [&](int a, int b) {
                if (d.nodes[a].bary != d.nodes[b].bary) return d.nodes[a].bary < d.nodes[b].bary;
                return d.nodes[a].name < d.nodes[b].name;
            });
        }
    }
    int order = 0;
    for (auto& [rank, col] : cols)
        for (int id : col) d.nodes[id].order = order++;
}

static void MeasureAndPlace(Design& d) {
    // Left margin must fit the longest input-port label (drawn left of the port).
    double pad = 70;
    for (const auto& n : d.nodes)
        if (n.kind == Kind::InPort) pad = std::max(pad, 24.0 + n.name.size() * 8.5);
    const double colGap = 165, rowGap = 24;
    auto textW = [](const std::string& s) { return s.size() * 7.0; };
    for (auto& n : d.nodes) {
        double pinW = 0;
        for (const auto& p : n.ins) pinW = std::max(pinW, textW(p.net.empty() ? p.id : p.net));
        for (const auto& p : n.outs) pinW = std::max(pinW, textW(p.net.empty() ? p.id : p.net));
        const double nameW = textW(n.name);
        switch (n.kind) {
            case Kind::InPort:
            case Kind::OutPort:
                n.w = std::max(50.0, 18.0 + nameW);
                n.h = 22;
                break;
            case Kind::Hier:
                // room for the name above the box and pin labels inside
                n.w = std::max(120.0, std::max(nameW, pinW) + 26.0);
                n.h = std::max(50.0, 20.0 + std::max<size_t>(n.ins.size(), n.outs.size()) * 16.0);
                break;
            case Kind::Reg:
                n.w = std::max(80.0, std::max(nameW, pinW) + 24.0);
                n.h = std::max(54.0, 20.0 + std::max<size_t>(n.ins.size(), 1) * 16.0);
                break;
            default:
                n.w = std::max(76.0, std::max(nameW, pinW) + 24.0);
                // grow with the pin count: an 8-input adder in a fixed 42 px box
                // produced overlapping pin labels.
                n.h = std::max(42.0, 18.0 + std::max<size_t>(n.ins.size(), n.outs.size()) * 15.0);
                break;
        }
    }
    std::map<int, std::vector<int>> cols;
    for (size_t i = 0; i < d.nodes.size(); ++i) cols[d.nodes[i].rank].push_back(static_cast<int>(i));

    double x = pad;
    for (auto& [rank, col] : cols) {
        double widest = 0;
        for (int id : col) widest = std::max(widest, d.nodes[id].w);
        for (int id : col) d.nodes[id].x = x;
        x += widest + colGap;
    }
    double total = 0;
    for (auto& [rank, col] : cols) {
        double h = 0;
        for (int id : col) h += d.nodes[id].h;
        h += rowGap * std::max<int>(0, static_cast<int>(col.size()) - 1);
        total = std::max(total, h);
    }
    for (auto& [rank, col] : cols) {
        double h = 0;
        for (int id : col) h += d.nodes[id].h;
        h += rowGap * std::max<int>(0, static_cast<int>(col.size()) - 1);
        double y = pad + (total - h) / 2.0;
        for (int id : col) {
            d.nodes[id].y = y;
            y += d.nodes[id].h + rowGap;
        }
    }
    d.width = x + pad;
    d.height = total + 2 * pad;
}

static double PinY(const Node& n, bool isOut, const std::string& pinId) {
    const auto& pins = isOut ? n.outs : n.ins;
    size_t idx = 0;
    for (size_t i = 0; i < pins.size(); ++i) {
        if (pins[i].id == pinId) { idx = i; break; }
    }
    const double step = n.h / (static_cast<double>(std::max<size_t>(pins.size(), 1)) + 1.0);
    return n.y + step * (idx + 1);
}

static void RouteDesign(Design& d) {
    std::map<int, std::vector<double>> channels;
    double topUsed = 0;
    const double topBase = 24;
    for (auto& e : d.edges) {
        if (e.src < 0 || e.dst < 0) continue;
        const Node& src = d.nodes[e.src];
        const Node& dst = d.nodes[e.dst];
        const std::string srcPin = src.outs.empty() ? "" : src.outs.front().id;
        const std::string dstPin = dst.ins.empty() ? "" : dst.ins.front().id;
        const double sy = PinY(src, true, srcPin);
        const double dy = PinY(dst, false, dstPin);
        const double sx = src.x + src.w;
        const double dx = dst.x;
        e.pts.clear();
        if (dst.rank - src.rank <= 1) {
            const int key = static_cast<int>((sx + dx) / 2.0 / 8.0);
            auto& used = channels[key];
            double off = 0;
            bool clash = true;
            while (clash) {
                clash = false;
                for (double u : used) if (std::fabs(u - off) < 5) { clash = true; off += 6; break; }
            }
            used.push_back(off);
            const double xm = (sx + dx) / 2.0 + off;
            e.pts = {{sx, sy}, {xm, sy}, {xm, dy}, {dx, dy}};
        } else {
            const double ty = topBase - topUsed * 7;
            topUsed += 1;
            e.pts = {{sx, sy}, {sx + 12, sy}, {sx + 12, ty}, {dx - 12, ty}, {dx - 12, dy}, {dx, dy}};
        }
    }
    // shift everything down so top bypass tracks stay on canvas
    double minY = 1e9;
    for (auto& e : d.edges) for (auto& p : e.pts) minY = std::min(minY, p.m_y);
    if (minY < 40) {
        const double shift = 40 - minY + 20;
        for (auto& n : d.nodes) n.y += shift;
        for (auto& e : d.edges) for (auto& p : e.pts) p.m_y += shift;
        d.height += shift;
    }
}

// ---------------------------------------------------------------- draw
static void DrawDesign(wxGraphicsContext* gc, const Design& d, const wxString& title,
                       int selected = -1, const std::set<int>* related = nullptr,
                       const std::set<int>* expanded = nullptr) {
    const bool hasSel = selected >= 0 && selected < static_cast<int>(d.nodes.size());
    gc->SetBrush(wxBrush(kBg));
    gc->SetPen(*wxTRANSPARENT_PEN);
    gc->DrawRectangle(0, 0, d.width, d.height);

    gc->SetFont(wxFontInfo(9), kText);
    for (const auto& e : d.edges) {
        if (e.pts.size() < 2) continue;
        const bool hot = hasSel && (e.src == selected || e.dst == selected);
        const wxColour colour = hot ? kWireHot : (e.width > 1 ? kBus : kWire);
        const double penWidth = hot ? 2.5 : (e.width > 1 ? 2.0 : 1.0);
        // bus expansion (M1): when the source node is expanded, one line per bit
        if (expanded != nullptr && e.width > 1 && expanded->count(e.src) > 0) {
            gc->SetPen(wxPen(colour, 1.0));
            for (int bit = 0; bit < e.width; ++bit) {
                const double off = (bit - (e.width - 1) / 2.0) * 3.0;
                wxGraphicsPath bitPath = gc->CreatePath();
                bitPath.MoveToPoint(e.pts[0].m_x, e.pts[0].m_y + off);
                for (size_t i = 1; i < e.pts.size(); ++i)
                    bitPath.AddLineToPoint(e.pts[i].m_x, e.pts[i].m_y + off);
                gc->StrokePath(bitPath);
            }
            continue;
        }
        gc->SetPen(wxPen(colour, penWidth));
        {
            wxGraphicsPath path = gc->CreatePath();
            path.MoveToPoint(e.pts[0]);
            for (size_t i = 1; i < e.pts.size(); ++i) path.AddLineToPoint(e.pts[i]);
            gc->StrokePath(path);
        }
        if (e.pts.size() >= 3) {
            gc->SetBrush(wxBrush(colour));
            gc->DrawEllipse(e.pts[1].m_x - 2, e.pts[1].m_y - 2, 4, 4);
        }
    }

    for (const auto& n : d.nodes) {
        wxGraphicsPath path = gc->CreatePath();
        switch (n.kind) {
            case Kind::InPort:
            case Kind::OutPort: {
                const double h = n.h, tip = h / 2.0;
                if (n.kind == Kind::InPort) {
                    path.MoveToPoint(n.x, n.y);
                    path.AddLineToPoint(n.x + n.w - tip, n.y);
                    path.AddLineToPoint(n.x + n.w, n.y + tip);
                    path.AddLineToPoint(n.x + n.w - tip, n.y + h);
                    path.AddLineToPoint(n.x, n.y + h);
                } else {
                    path.MoveToPoint(n.x + tip, n.y);
                    path.AddLineToPoint(n.x + n.w, n.y);
                    path.AddLineToPoint(n.x + n.w, n.y + h);
                    path.AddLineToPoint(n.x + tip, n.y + h);
                    path.AddLineToPoint(n.x, n.y + tip);
                }
                path.CloseSubpath();
                gc->SetBrush(wxBrush(kPortFill));
                gc->SetPen(wxPen(kPortEdge, 1.0));
                gc->FillPath(path);
                gc->StrokePath(path);
                gc->SetFont(wxFontInfo(10), kText);
                if (n.kind == Kind::InPort)
                    gc->DrawText(wxString::FromUTF8(n.name), n.x - 12 - n.name.size() * 7.0, n.y + 3);
                else
                    gc->DrawText(wxString::FromUTF8(n.name), n.x + n.w + 10, n.y + 3);
                break;
            }
            case Kind::Hier:
            case Kind::Reg:
            case Kind::Comb:
            default: {
                const wxColour fill = n.kind == Kind::Hier ? kHierFill
                                    : n.kind == Kind::Reg  ? kRegFill : kCombFill;
                const wxColour edge = n.kind == Kind::Hier ? kHierEdge
                                    : n.kind == Kind::Reg  ? kRegEdge : kCombEdge;
                // Technology-map primitives get distinctive silhouettes:
                //   LUT*  rounded box + one tick per input
                //   DFF*  box with a clock triangle on the CLK pin
                //   ALU*  trapezoid
                const bool isLut = n.type.rfind("LUT", 0) == 0;
                const bool isDff = n.type.rfind("DFF", 0) == 0;
                const bool isAlu = n.type.rfind("ALU", 0) == 0;
                if (isAlu) {
                    const double in = std::min(10.0, n.w * 0.12);
                    path.MoveToPoint(n.x + in, n.y);
                    path.AddLineToPoint(n.x + n.w, n.y);
                    path.AddLineToPoint(n.x + n.w, n.y + n.h);
                    path.AddLineToPoint(n.x + in, n.y + n.h);
                    path.AddLineToPoint(n.x, n.y + n.h / 2.0);
                    path.CloseSubpath();
                } else if (isLut) {
                    const double r = 4.0;
                    path.MoveToPoint(n.x + r, n.y);
                    path.AddLineToPoint(n.x + n.w - r, n.y);
                    path.AddLineToPoint(n.x + n.w, n.y + r);
                    path.AddLineToPoint(n.x + n.w, n.y + n.h - r);
                    path.AddLineToPoint(n.x + n.w - r, n.y + n.h);
                    path.AddLineToPoint(n.x + r, n.y + n.h);
                    path.AddLineToPoint(n.x, n.y + n.h - r);
                    path.AddLineToPoint(n.x, n.y + r);
                    path.CloseSubpath();
                } else {
                    path.AddRectangle(n.x, n.y, n.w, n.h);
                }
                gc->SetBrush(wxBrush(fill));
                gc->SetPen(wxPen(edge, 1.0));
                gc->FillPath(path);
                gc->StrokePath(path);
                if (isLut) {
                    gc->SetPen(wxPen(edge, 1.0));
                    for (size_t i = 0; i < n.ins.size(); ++i) {
                        const double py = n.y + n.h / (n.ins.size() + 1.0) * (i + 1);
                        gc->StrokeLine(n.x, py, n.x + 4, py);
                    }
                }
                if (isDff) {
                    for (size_t i = 0; i < n.ins.size(); ++i) {
                        if (n.ins[i].id.rfind("CLK", 0) != 0) continue;
                        const double py = n.y + n.h / (n.ins.size() + 1.0) * (i + 1);
                        gc->SetPen(wxPen(wxColour(60, 60, 60), 1.0));
                        gc->StrokeLine(n.x, py - 4, n.x + 6, py);
                        gc->StrokeLine(n.x + 6, py, n.x, py + 4);
                    }
                }
                // name ABOVE the box (Quartus puts "Equal0" over the symbol)
                gc->SetFont(wxFontInfo(10).Bold(), kLabel);
                gc->DrawText(wxString::FromUTF8(n.name), n.x + 2, n.y - 15);
                gc->SetFont(wxFontInfo(8), kText);
                // Hierarchical boxes label their ports (A/B/clk/...); primitive
                // cells label their pin roles (A[0]/B[0]/Y/CLK/D).  Using the net
                // name inside a primitive just repeats the cell name (overlap).
                const bool portLabels = n.kind == Kind::Hier;
                for (size_t i = 0; i < n.ins.size(); ++i) {
                    const double py = n.y + n.h / (n.ins.size() + 1.0) * (i + 1);
                    const std::string text =
                        (portLabels || n.ins[i].bit > 1)
                            ? (n.ins[i].net.empty() ? n.ins[i].id : n.ins[i].net)
                            : n.ins[i].id;
                    gc->DrawText(wxString::FromUTF8(text), n.x + 4, py - 6);
                }
                for (size_t i = 0; i < n.outs.size(); ++i) {
                    const double py = n.y + n.h / (n.outs.size() + 1.0) * (i + 1);
                    const std::string text =
                        (portLabels || n.outs[i].bit > 1)
                            ? (n.outs[i].net.empty() ? n.outs[i].id : n.outs[i].net)
                            : n.outs[i].id;
                    const wxString txt = wxString::FromUTF8(text);
                    gc->DrawText(txt, n.x + n.w - 6 - txt.length() * 5.0, py - 6);
                }
                break;
            }
        }
    }

    // selection / fan-in-out halo, drawn last so it sits on top of the nodes
    if (hasSel || (related != nullptr && !related->empty())) {
        for (size_t i = 0; i < d.nodes.size(); ++i) {
            const Node& n = d.nodes[i];
            const bool isSelected = hasSel && static_cast<int>(i) == selected;
            const bool isRelated = related != nullptr && related->count(static_cast<int>(i)) > 0;
            if (!isSelected && !isRelated) continue;
            gc->SetBrush(*wxTRANSPARENT_BRUSH);
            gc->SetPen(wxPen(isSelected ? kSelColour : kRelColour, isSelected ? 3.0 : 2.0));
            gc->DrawRectangle(n.x - 3, n.y - 3, n.w + 6, n.h + 6);
        }
    }

    gc->SetFont(wxFontInfo(11).Bold(), kText);
    gc->DrawText(title, 20, 10);
    gc->SetFont(wxFontInfo(9), wxColour(110, 110, 110));
    gc->DrawText(wxString::Format("nodes %d   wires %d   columns %d",
                                  static_cast<int>(d.nodes.size()),
                                  static_cast<int>(d.edges.size()), d.columns), 20, 26);
}

// ---------------------------------------------------------------- fsm
// State-machine support (M2).  Data comes from the yosys `$fsm` cell, which is
// only produced by `fsm_detect; fsm_extract` (the plain `fsm` pass maps FSMs to
// gates and destroys the table).  State *names* are not in the cell, so they are
// recovered from the Verilog `localparam ... = 2'dN` declarations.
struct FsmState {
    int index = 0;
    int enc = 0;
    std::string name;
    double x = 0, y = 0;
};

struct FsmTrans {
    int from = 0, to = 0;
    std::string cond;
};

struct FsmModel {
    bool valid = false;
    std::string module;
    int stateBits = 0, stateNum = 0, stateLog2 = 0, ctrlInWidth = 0;
    std::vector<FsmState> states;
    std::vector<std::string> ctrlNames;
    std::vector<FsmTrans> trans;
};

static std::string BitsToString(const json& v) {
    if (v.is_array()) {
        std::string s;
        for (const auto& bit : v) s += bit.dump().find('"') != std::string::npos ? bit.get<std::string>() : bit.dump();
        return s;
    }
    if (v.is_string()) return v.get<std::string>();
    return "";
}

static json GetParam(const json& prm, const char* key) {
    return prm.contains(key) ? prm[key] : json();
}

static int BitsToInt(const json& v) {
    const std::string s = BitsToString(v);
    if (s.empty()) return 0;
    int value = 0;
    for (char c : s) {
        if (c != '0' && c != '1') continue;
        value = value * 2 + (c - '0');
    }
    return value;
}

/// `$eq$uart_fsm.v:17$3_Y` -> `eq@17`, `rx` -> `rx`
static std::string CleanNetName(const std::string& n) {
    std::string s = n;
    if (!s.empty() && s[0] == '$') {
        std::string kind;
        size_t i = 1;
        while (i < s.size() && s[i] != '$') kind += s[i++];
        std::string line;
        const size_t colon = s.find(':', i);
        if (colon != std::string::npos) {
            const size_t dot = s.find('.', colon);
            for (size_t k = colon + 1; k < s.size() && k != dot && isdigit((unsigned char)s[k]); ++k) line += s[k];
        }
        if (!kind.empty() && !line.empty()) return kind + "@" + line;
        if (!kind.empty()) return kind;
    }
    return s;
}

/// Recover `encoding -> STATE_NAME` from `localparam`/`parameter` declarations.
static std::vector<std::string> LoadLines(const std::string& path) {
    std::vector<std::string> lines;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

/// The ctrl nets are yosys-internal (`$eq$uart_fsm.v:19$5_Y`).  When it carries a
/// source line, show the real RTL condition (`clk_count == 10'd9`) instead.
static std::string ConditionFromSource(const std::vector<std::string>& lines, const std::string& rawNet) {
    const size_t colon = rawNet.rfind(':');
    if (colon == std::string::npos) return "";
    size_t i = colon + 1;
    std::string num;
    while (i < rawNet.size() && std::isdigit(static_cast<unsigned char>(rawNet[i]))) num += rawNet[i++];
    if (num.empty()) return "";
    const int lineNo = std::atoi(num.c_str());
    if (lineNo <= 0 || lineNo > static_cast<int>(lines.size())) return "";
    const std::string& text = lines[static_cast<size_t>(lineNo) - 1];
    const size_t ifPos = text.find("if");
    if (ifPos == std::string::npos) return "";
    const size_t open = text.find('(', ifPos);
    const size_t close = text.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close <= open) return "";
    std::string expr = text.substr(open + 1, close - open - 1);
    while (!expr.empty() && (expr.front() == ' ' || expr.front() == '\t')) expr.erase(expr.begin());
    while (!expr.empty() && (expr.back() == ' ' || expr.back() == '\t')) expr.pop_back();
    return expr;
}

static void ScanStateNames(const std::string& verilogPath, std::map<int, std::string>& enc2name) {
    std::ifstream in(verilogPath);
    if (!in) return;
    std::stringstream buffer;
    buffer << in.rdbuf();
    const std::string text = buffer.str();
    // IDENT = <size>'<base><digits>   (b/d/h)
    static const std::regex re(R"(([A-Za-z_]\w*)\s*=\s*(\d+)?'([bdhBDH])([0-9a-fA-F_]+))");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), re); it != std::sregex_iterator(); ++it) {
        const std::string name = (*it)[1].str();
        const std::string base = (*it)[3].str();
        std::string digits = (*it)[4].str();
        digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
        if (digits.empty()) continue;
        int value = 0;
        try {
            if (base == "b" || base == "B") value = std::stoi(digits, nullptr, 2);
            else if (base == "h" || base == "H") value = std::stoi(digits, nullptr, 16);
            else value = std::stoi(digits, nullptr, 10);
        } catch (...) {
            continue;
        }
        const bool looksLikeState = name.find("STATE") != std::string::npos ||
                                    name.find("IDLE") != std::string::npos;
        if (!looksLikeState) continue;
        if (!enc2name.count(value)) enc2name[value] = name;
    }
}

static FsmModel ParseFsm(const json& root, const std::string& verilogPath,
                                const std::string& kiss2Path) {
    FsmModel model;
    std::map<int, std::string> enc2name;
    ScanStateNames(verilogPath, enc2name);

    const json& modules = root.at("modules");
    for (auto it = modules.begin(); it != modules.end(); ++it) {
        const json cells = it.value().value("cells", json::object());
        for (auto c = cells.begin(); c != cells.end(); ++c) {
            if (c.value().value("type", "") != "$fsm") continue;
            const json prm = c.value().value("parameters", json::object());
            model.module = it.key();
            model.stateBits = BitsToInt(GetParam(prm, "STATE_BITS"));
            model.stateNum = BitsToInt(GetParam(prm, "STATE_NUM"));
            model.stateLog2 = BitsToInt(GetParam(prm, "STATE_NUM_LOG2"));
            model.ctrlInWidth = BitsToInt(GetParam(prm, "CTRL_IN_WIDTH"));
            const int ctrlOutWidth = BitsToInt(GetParam(prm, "CTRL_OUT_WIDTH"));

            const std::string stateTable = BitsToString(GetParam(prm, "STATE_TABLE"));
            const std::string transTable = BitsToString(GetParam(prm, "TRANS_TABLE"));
            const int transNum = BitsToInt(GetParam(prm, "TRANS_NUM"));

            // ctrl input bit -> readable name
            const json ctrlIn = c.value().value("connections", json::object()).value("CTRL_IN", json::array());
            std::map<int, std::string> bit2net;
            const json netnames = it.value().value("netnames", json::object());
            for (auto nn = netnames.begin(); nn != netnames.end(); ++nn)
                for (const auto& b : nn.value().value("bits", json::array()))
                    bit2net.emplace(b.dump().find('"') != std::string::npos ? std::stoi(b.get<std::string>()) : b.get<int>(), nn.key());
            const std::vector<std::string> srcLines = LoadLines(verilogPath);
            for (const auto& b : ctrlIn) {
                const int id = b.dump().find('"') != std::string::npos ? std::stoi(b.get<std::string>()) : b.get<int>();
                const std::string raw = bit2net.count(id) ? bit2net[id] : ("c" + std::to_string(id));
                std::string label = ConditionFromSource(srcLines, raw);
                if (label.empty()) label = CleanNetName(raw);
                model.ctrlNames.push_back(label);
            }

            for (int i = 0; i < model.stateNum; ++i) {
                FsmState st;
                st.index = i;
                // STATE_TABLE is packed right-to-left: state i occupies the bits
                // [len-1-(i*STATE_BITS+b)], with b=0 the LSB.  (Reading it left to
                // right assigned names to the wrong states.)
                st.enc = 0;
                for (int b = 0; b < model.stateBits; ++b) {
                    const int pos = static_cast<int>(stateTable.size()) - 1 - (i * model.stateBits + b);
                    if (pos >= 0 && stateTable[static_cast<size_t>(pos)] == '1') st.enc |= (1 << b);
                }
                st.name = enc2name.count(st.enc) ? enc2name[st.enc] : ("S" + std::to_string(i));
                model.states.push_back(st);
            }

            // Transitions come from the KISS2 export, which yosys writes with
            // `fsm_export -o <file>`: one line per transition,
            //     <inputs> <present_state> <next_state> <outputs>
            // e.g.  ---1 s0 s2 1000100
            // Hand-decoding TRANS_TABLE was tried first and produced reversed /
            // mismatched arrows; the KISS2 text is the same data, unambiguous.
            const std::vector<std::string> kiss =
                kiss2Path.empty() ? std::vector<std::string>() : LoadLines(kiss2Path);
            for (const auto& line : kiss) {
                if (line.empty() || line[0] == '.') continue;
                std::istringstream iss(line);
                std::string inputs, present, next, outputs;
                if (!(iss >> inputs >> present >> next >> outputs)) continue;
                auto stateIndex = [](const std::string& s) -> int {
                    if (s.size() < 2 || s[0] != 's') return -1;
                    try { return std::stoi(s.substr(1)); } catch (...) { return -1; }
                };
                FsmTrans t;
                t.from = stateIndex(present);
                t.to = stateIndex(next);
                if (t.from < 0 || t.to < 0) continue;
                // KISS2 input columns are most-significant-first, i.e. the LEFTMOST
                // column is ctrl bit (ctrlInWidth-1).
                std::vector<std::string> terms;
                for (size_t col = 0; col < inputs.size(); ++col) {
                    const char ch = inputs[col];
                    if (ch == '-') continue;
                    const size_t bit = inputs.size() - 1 - col;
                    const std::string name = bit < model.ctrlNames.size()
                                                 ? model.ctrlNames[bit]
                                                 : ("c" + std::to_string(bit));
                    terms.push_back(ch == '1' ? name : ("!" + name));
                }
                if (terms.empty()) t.cond = "1";
                else {
                    for (size_t k = 0; k < terms.size(); ++k) t.cond += (k ? " & " : "") + terms[k];
                }
                model.trans.push_back(t);
            }
            model.valid = !model.states.empty();
            (void)transNum;
            (void)transTable;
            return model;
        }
    }
    return model;
}

static void LayoutFsm(FsmModel& m, double& width, double& height) {
    constexpr double kPi = 3.14159265358979323846;
    const int n = static_cast<int>(m.states.size());
    const double radius = std::max(150.0, n * 44.0);
    const double cx = 120.0 + radius + 80.0;
    const double cy = 110.0 + radius;
    for (int i = 0; i < n; ++i) {
        const double angle = -kPi / 2.0 + 2.0 * kPi * i / n;
        m.states[i].x = cx + radius * std::cos(angle);
        m.states[i].y = cy + radius * std::sin(angle);
    }
    width = cx + radius + 120.0;
    height = cy + radius + 60.0;
}

static void DrawArrowHead(wxGraphicsContext* gc, double tipX, double tipY, double dirX, double dirY,
                          double size, const wxColour& colour) {
    const double len = std::sqrt(dirX * dirX + dirY * dirY);
    if (len < 1e-6) return;
    dirX /= len; dirY /= len;
    const double nx = -dirY, ny = dirX;
    wxGraphicsPath p = gc->CreatePath();
    p.MoveToPoint(tipX, tipY);
    p.AddLineToPoint(tipX - dirX * size + nx * size * 0.45, tipY - dirY * size + ny * size * 0.45);
    p.AddLineToPoint(tipX - dirX * size - nx * size * 0.45, tipY - dirY * size - ny * size * 0.45);
    p.CloseSubpath();
    gc->SetBrush(wxBrush(colour));
    gc->SetPen(*wxTRANSPARENT_PEN);
    gc->FillPath(p);
}

namespace fsmui {
constexpr double kRowH = 20.0;
constexpr double kTableW = 520.0;
constexpr double kEncW = 230.0;
constexpr double kLeftPad = 40.0;
constexpr double kGap = 30.0;
constexpr double kStateRadius = 22.0;
}  // namespace fsmui

/// Positions the states and returns the canvas size (pure measurement, no drawing).
static void FsmExtent(FsmModel& m, double& width, double& height) {
    double dw = 0, dh = 0;
    LayoutFsm(m, dw, dh);
    const double tableH = fsmui::kRowH * (static_cast<int>(m.trans.size()) + 1) + 12.0;
    const double encH = fsmui::kRowH * (static_cast<int>(m.states.size()) + 1) + 12.0;
    width = std::max(dw, fsmui::kLeftPad + fsmui::kTableW + fsmui::kGap + fsmui::kEncW + fsmui::kLeftPad);
    height = (dh + 20.0) + std::max(tableH, encH) + 30.0;
}

static void DrawFsm(wxGraphicsContext* gc, FsmModel& m, const wxString& title,
                    double& outWidth, double& outHeight,
                    int selState = -1, int selTrans = -1) {
    const double R = fsmui::kStateRadius;
    double dw = 0, dh = 0;
    LayoutFsm(m, dw, dh);

    // ---- tables (below the diagram)
    const double rowH = fsmui::kRowH, tableW = fsmui::kTableW, encW = fsmui::kEncW;
    const double transTop = dh + 20.0;
    const double tableH = rowH * (static_cast<int>(m.trans.size()) + 1) + 12.0;
    const double encH = rowH * (static_cast<int>(m.states.size()) + 1) + 12.0;
    outWidth = std::max(dw, fsmui::kLeftPad + tableW + fsmui::kGap + encW + fsmui::kLeftPad);
    outHeight = transTop + std::max(tableH, encH) + 30.0;

    gc->SetBrush(wxBrush(kBg));
    gc->SetPen(*wxTRANSPARENT_PEN);
    gc->DrawRectangle(0, 0, outWidth, outHeight);

    // ---- transitions
    gc->SetFont(wxFontInfo(8), kText);
    for (size_t ti = 0; ti < m.trans.size(); ++ti) {
        const FsmTrans& t = m.trans[ti];
        if (t.from < 0 || t.to < 0 || t.from >= (int)m.states.size() || t.to >= (int)m.states.size()) continue;
        const FsmState& a = m.states[t.from];
        const FsmState& b = m.states[t.to];
        const bool hot = static_cast<int>(ti) == selTrans || t.from == selState || t.to == selState;
        const wxColour arcColour = hot ? kSelColour : kWire;
        const double arcWidth = hot ? 2.4 : 1.0;
        gc->SetPen(wxPen(arcColour, arcWidth));
        gc->SetBrush(*wxTRANSPARENT_BRUSH);
        if (t.from == t.to) {
            // self loop above the state
            const double top = a.y - R;
            wxGraphicsPath p = gc->CreatePath();
            p.MoveToPoint(a.x - R * 0.55, top + 6);
            p.AddCurveToPoint(a.x - 16, top - 34, a.x + 16, top - 34, a.x + R * 0.55, top + 6);
            gc->StrokePath(p);
            DrawArrowHead(gc, a.x + R * 0.55, top + 6, 0.6, 1.0, 9, arcColour);
            gc->DrawText(wxString::FromUTF8(t.cond), a.x - 8, top - 46);
        } else {
            const double dx = b.x - a.x, dy = b.y - a.y;
            const double len = std::sqrt(dx * dx + dy * dy);
            if (len < 1e-6) continue;
            const double ux = dx / len, uy = dy / len;
            const double sx = a.x + ux * R, sy = a.y + uy * R;
            const double ex = b.x - ux * R, ey = b.y - uy * R;
            const double bulge = (t.to > t.from ? 1.0 : -1.0) * (28.0 + 14.0 * (m.trans.size() > 6 ? 1 : 0));
            const double mx = (sx + ex) / 2.0 - uy * bulge;
            const double my = (sy + ey) / 2.0 + ux * bulge;
            wxGraphicsPath p = gc->CreatePath();
            p.MoveToPoint(sx, sy);
            p.AddQuadCurveToPoint(mx, my, ex, ey);
            gc->StrokePath(p);
            DrawArrowHead(gc, ex, ey, ex - mx, ey - my, 9, arcColour);
            gc->DrawText(wxString::FromUTF8(t.cond), mx + 4, my - 10);
        }
    }

    // ---- states
    for (size_t si = 0; si < m.states.size(); ++si) {
        const FsmState& s = m.states[si];
        const bool sel = static_cast<int>(si) == selState;
        gc->SetBrush(wxBrush(wxColour(255, 255, 214)));
        gc->SetPen(wxPen(sel ? kSelColour : wxColour(150, 140, 60), sel ? 3.0 : 1.2));
        gc->DrawEllipse(s.x - R, s.y - R, 2 * R, 2 * R);
        gc->SetFont(wxFontInfo(10).Bold(), kLabel);
        const double tw = s.name.size() * 7.0;
        gc->DrawText(wxString::FromUTF8(s.name), s.x - tw / 2.0, s.y - R - 20);
        gc->SetFont(wxFontInfo(7), wxColour(120, 110, 60));
        const wxString code = wxString::Format("%d", s.enc);
        gc->DrawText(code, s.x - 4, s.y - 6);
    }

    // ---- transition table
    auto cell = [&](double x, double y, double w, const wxString& text) {
        gc->DrawText(text, x + 4, y + 4);
        (void)w;
    };
    gc->SetFont(wxFontInfo(9).Bold(), kText);
    gc->DrawText("Transition Table", 40, transTop - 2);
    gc->SetFont(wxFontInfo(8).Bold(), kText);
    double ty = transTop + 16;
    gc->SetPen(wxPen(wxColour(200, 200, 200), 1.0));
    gc->StrokeLine(40, ty + rowH, 40 + tableW, ty + rowH);
    cell(40, ty, 160, "Source");
    cell(40 + 160, ty, 160, "Destination");
    cell(40 + 320, ty, 200, "Condition");
    ty += rowH;
    gc->SetFont(wxFontInfo(8), kText);
    for (size_t ti = 0; ti < m.trans.size(); ++ti) {
        const FsmTrans& t = m.trans[ti];
        const bool sel = static_cast<int>(ti) == selTrans;
        if (sel) {
            gc->SetBrush(wxBrush(wxColour(255, 232, 204)));
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->DrawRectangle(38, ty - 2, tableW + 4, rowH);
            gc->SetPen(wxPen(kSelColour, 1.0));
        }
        const std::string src = t.from < (int)m.states.size() ? m.states[t.from].name : "?";
        const std::string dst = t.to < (int)m.states.size() ? m.states[t.to].name : "?";
        cell(40, ty, 160, wxString::FromUTF8(src));
        cell(40 + 160, ty, 160, wxString::FromUTF8(dst));
        cell(40 + 320, ty, 200, wxString::FromUTF8(t.cond));
        ty += rowH;
    }

    // ---- encoding table
    double ex0 = 40 + tableW + 30;
    gc->SetFont(wxFontInfo(9).Bold(), kText);
    gc->DrawText("Encoding", ex0, transTop - 2);
    gc->SetFont(wxFontInfo(8).Bold(), kText);
    double ey = transTop + 16;
    cell(ex0, ey, 120, "State");
    cell(ex0 + 120, ey, 90, "Encoding");
    ey += rowH;
    gc->SetFont(wxFontInfo(8), kText);
    for (const auto& s : m.states) {
        cell(ex0, ey, 120, wxString::FromUTF8(s.name));
        wxString bin;
        for (int b = m.stateBits - 1; b >= 0; --b) bin += ((s.enc >> b) & 1) ? "1" : "0";
        cell(ex0 + 120, ey, 90, bin);
        ey += rowH;
    }

    gc->SetFont(wxFontInfo(11).Bold(), kText);
    gc->DrawText(title, 20, 12);
    gc->SetFont(wxFontInfo(9), wxColour(110, 110, 110));
    gc->DrawText(wxString::Format("FSM %s   states %d   transitions %d   ctrl_in %d",
                                  wxString::FromUTF8(m.module),
                                  static_cast<int>(m.states.size()),
                                  static_cast<int>(m.trans.size()),
                                  m.ctrlInWidth), 20, 28);
}

// ---------------------------------------------------------------- fsm canvas
class FsmCanvas : public wxPanel {
public:
    explicit FsmCanvas(wxWindow* parent) : wxPanel(parent, wxID_ANY) {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(kBg);
        Bind(wxEVT_PAINT, &FsmCanvas::OnPaint, this);
        Bind(wxEVT_LEFT_DOWN, &FsmCanvas::OnLeftDown, this);
        Bind(wxEVT_SIZE, [this](wxSizeEvent& e) { Refresh(); e.Skip(); });
        Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent& e) {
            zoom_ = std::max(0.3, std::min(zoom_ * (e.GetWheelRotation() > 0 ? 1.15 : 1.0 / 1.15), 4.0));
            Refresh();
        });
    }

    void SetModel(FsmModel model) {
        model_ = std::move(model);
        selState_ = selTrans_ = -1;
        zoom_ = 1.0;
        if (model_.valid) FsmExtent(model_, width_, height_);
        Refresh();
    }
    bool HasModel() const { return model_.valid; }
    int SelectedState() const { return selState_; }
    int SelectedTrans() const { return selTrans_; }

private:
    void OnPaint(wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(kBg));
        dc.Clear();
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (!gc) return;
        gc->Scale(zoom_, zoom_);
        if (model_.valid) {
            double w = width_, h = height_;
            DrawFsm(gc.get(), model_,
                    wxString::FromUTF8("FSM: " + model_.module), w, h, selState_, selTrans_);
        } else {
            gc->SetFont(wxFontInfo(11), wxColour(120, 120, 120));
            gc->DrawText("No state machine found (or not synthesized yet).", 40, 40);
        }
    }

    void OnLeftDown(wxMouseEvent& event) {
        if (!model_.valid) return;
        const wxPoint2DDouble p(event.GetPosition().x / zoom_, event.GetPosition().y / zoom_);
        const double R = fsmui::kStateRadius;
        // 1) state circles
        for (size_t i = 0; i < model_.states.size(); ++i) {
            const FsmState& s = model_.states[i];
            const double dx = p.m_x - s.x, dy = p.m_y - s.y;
            if (dx * dx + dy * dy <= (R + 4) * (R + 4)) {
                selState_ = static_cast<int>(i);
                selTrans_ = -1;
                Refresh();
                return;
            }
        }
        // 2) transition table rows (layout matches DrawFsm)
        double dw = 0, dh = 0;
        LayoutFsm(model_, dw, dh);
        const double rowTop = dh + 20.0 + 16.0 + fsmui::kRowH;
        for (size_t k = 0; k < model_.trans.size(); ++k) {
            const double y0 = rowTop + fsmui::kRowH * k;
            if (p.m_x >= fsmui::kLeftPad - 2 &&
                p.m_x <= fsmui::kLeftPad + fsmui::kTableW + 2 &&
                p.m_y >= y0 - 2 && p.m_y <= y0 + fsmui::kRowH) {
                selTrans_ = static_cast<int>(k);
                selState_ = -1;
                Refresh();
                return;
            }
        }
        selState_ = selTrans_ = -1;
        Refresh();
    }

    FsmModel model_;
    double width_ = 800, height_ = 600, zoom_ = 1.0;
    int selState_ = -1, selTrans_ = -1;
};

// ---------------------------------------------------------------- sta report
// First cut of the timing layer (see docs/timequest-reverse.md).  Data comes from
// `nextpnr --report r.json --detailed-timing-report`, which carries what
// TimeQuest's report page shows: fmax per clock, worst paths, per-step delays.
struct StaFmax {
    std::string clock;
    double achieved = 0;
    double constraint = 0;
};

struct StaStep {
    double delay = 0;
    std::string fromCell, fromPort, toCell, toPort, net;
    int locX = -1, locY = -1;
};

struct StaPath {
    std::string from, to;
    std::vector<StaStep> steps;
    double total() const {
        double sum = 0;
        for (const auto& s : steps) sum += s.delay;
        return sum;
    }
};

struct StaUtil {
    std::string kind;
    int used = 0, available = 0;
};

struct StaReport {
    bool valid = false;
    std::string source;
    std::vector<StaFmax> fmax;
    std::vector<StaPath> paths;
    std::vector<StaUtil> util;
};

static StaReport ParseStaReport(const std::string& text, const std::string& source) {
    StaReport r;
    r.source = source;
    const json d = json::parse(text);
    if (d.contains("fmax")) {
        for (auto it = d["fmax"].begin(); it != d["fmax"].end(); ++it) {
            StaFmax f;
            f.clock = it.key();
            f.achieved = it.value().value("achieved", 0.0);
            f.constraint = it.value().value("constraint", 0.0);
            r.fmax.push_back(f);
        }
    }
    if (d.contains("critical_paths")) {
        for (const auto& cp : d["critical_paths"]) {
            StaPath p;
            p.from = cp.value("from", "");
            p.to = cp.value("to", "");
            for (const auto& item : cp.value("path", json::array())) {
                StaStep s;
                s.delay = item.value("delay", 0.0);
                if (item.contains("from")) {
                    s.fromCell = item["from"].value("cell", "");
                    s.fromPort = item["from"].value("port", "");
                }
                if (item.contains("to")) {
                    s.toCell = item["to"].value("cell", "");
                    s.toPort = item["to"].value("port", "");
                }
                s.net = item.value("net", "");
                if (item.contains("to") && item["to"].contains("loc") && item["to"]["loc"].size() >= 2) {
                    s.locX = item["to"]["loc"][0].get<int>();
                    s.locY = item["to"]["loc"][1].get<int>();
                }
                p.steps.push_back(s);
            }
            r.paths.push_back(p);
        }
    }
    if (d.contains("utilization")) {
        for (auto it = d["utilization"].begin(); it != d["utilization"].end(); ++it) {
            const int used = it.value().value("used", 0);
            if (used <= 0) continue;
            StaUtil u;
            u.kind = it.key();
            u.used = used;
            u.available = it.value().value("available", 0);
            r.util.push_back(u);
        }
        std::sort(r.util.begin(), r.util.end(),
                  [](const StaUtil& a, const StaUtil& b) { return a.used > b.used; });
    }
    r.valid = !r.fmax.empty() || !r.paths.empty();
    return r;
}

static void DrawSta(wxGraphicsContext* gc, const StaReport& r, const wxString& title,
                    double& outWidth, double& outHeight) {
    const double pad = 24.0;
    const int rows = static_cast<int>(r.fmax.size()) + (r.paths.empty() ? 0 : static_cast<int>(r.paths[0].steps.size()))
                   + static_cast<int>(r.util.size()) + 8;
    outWidth = 1020;
    outHeight = 100 + 20.0 * rows + pad;
    gc->SetBrush(wxBrush(kBg));
    gc->SetPen(*wxTRANSPARENT_PEN);
    gc->DrawRectangle(0, 0, outWidth, outHeight);
    gc->SetFont(wxFontInfo(12).Bold(), kText);
    gc->DrawText(title, pad, 14);

    double y = 48;
    auto section = [&](const wxString& name) {
        gc->SetFont(wxFontInfo(10).Bold(), kText);
        gc->DrawText(name, pad, y);
        y += 20;
    };
    auto line = [&](const wxString& a, const wxString& b, const wxString& c, const wxString& d) {
        gc->SetFont(wxFontInfo(9), kText);
        gc->DrawText(a, pad + 8, y);
        gc->DrawText(b, pad + 300, y);
        gc->DrawText(c, pad + 520, y);
        gc->DrawText(d, pad + 740, y);
        y += 18;
    };

    section("Fmax / clocks");
    line("Clock", "Achieved (MHz)", "Constraint (MHz)", "Status");
    for (const auto& f : r.fmax) {
        line(wxString::FromUTF8(f.clock), wxString::Format("%.2f", f.achieved),
             wxString::Format("%.0f", f.constraint),
             wxString::FromUTF8(f.achieved >= f.constraint ? "PASS" : "FAIL"));
    }
    y += 8;

    section("Critical path (worst)");
    if (r.paths.empty()) {
        line("(no paths in report)", "", "", "");
    } else {
        const StaPath& p = r.paths[0];
        gc->SetFont(wxFontInfo(8), wxColour(90, 90, 90));
        gc->DrawText(wxString::Format("%s  ->  %s   total %.3f ns",
                                      wxString::FromUTF8(p.from), wxString::FromUTF8(p.to),
                                      p.total()), pad + 8, y);
        y += 18;
        line("#", "Cell / port", "Net", "Delay (ns)");
        double cumulative = 0;
        for (size_t i = 0; i < p.steps.size(); ++i) {
            const StaStep& s = p.steps[i];
            cumulative += s.delay;
            const wxString where = s.toCell.empty()
                                       ? wxString::FromUTF8(s.fromCell + "." + s.fromPort)
                                       : wxString::FromUTF8(s.toCell + "." + s.toPort);
            line(wxString::Format("%d", static_cast<int>(i + 1)), where, wxString::FromUTF8(s.net),
                 wxString::Format("%.3f  (acc %.3f)", s.delay, cumulative));
        }
    }
    y += 8;

    section("Utilization (used > 0)");
    line("Resource", "Used", "Available", "Percent");
    for (const auto& u : r.util) {
        const double pct = u.available > 0 ? 100.0 * u.used / u.available : 0.0;
        line(wxString::FromUTF8(u.kind), wxString::Format("%d", u.used),
             wxString::Format("%d", u.available), wxString::Format("%.1f%%", pct));
    }
}

// ---------------------------------------------------------------- utf-8 offsets
// wxTextCtrl 的位置是字符索引，SourceMap 的坐标系是字节。两者按 UTF-8 码点互换：
// 合法多字节序列算 1 个字符；非法首字节也按 1 个字符回退，保证与逐字节读取一致。
static size_t Utf8Step(const std::string& b, size_t i) {
    const unsigned char c = static_cast<unsigned char>(b[i]);
    size_t len = 1;
    if (c < 0x80) len = 1;
    else if ((c >> 5) == 0x6) len = 2;
    else if ((c >> 4) == 0xE) len = 3;
    else if ((c >> 3) == 0x1E) len = 4;
    if (len > 1) {
        if (i + len > b.size()) return 1;
        for (size_t k = 1; k < len; ++k)
            if ((static_cast<unsigned char>(b[i + k]) >> 6) != 0x2) return 1;
    }
    return len;
}

static size_t Utf8ByteToChar(const std::string& b, size_t byteOffset) {
    size_t i = 0, chars = 0;
    while (i < b.size() && i < byteOffset) {
        i += Utf8Step(b, i);
        ++chars;
    }
    return chars;
}

static size_t Utf8CharToByte(const std::string& b, size_t charIndex) {
    size_t i = 0, chars = 0;
    while (i < b.size() && chars < charIndex) {
        i += Utf8Step(b, i);
        ++chars;
    }
    return i;
}

// ---------------------------------------------------------------- canvas
static double DistToSegment(double px, double py, const wxPoint2DDouble& a,
                            const wxPoint2DDouble& b) {
    const double dx = b.m_x - a.m_x, dy = b.m_y - a.m_y;
    const double len2 = dx * dx + dy * dy;
    double t = len2 > 0 ? ((px - a.m_x) * dx + (py - a.m_y) * dy) / len2 : 0.0;
    t = std::max(0.0, std::min(1.0, t));
    return std::hypot(px - (a.m_x + t * dx), py - (a.m_y + t * dy));
}

class Canvas : public wxPanel {
public:
    using SelectHandler = std::function<void(int)>;
    using EnterHandler = std::function<void(const std::string&)>;   // drill into a submodule
    using EdgeHandler = std::function<void(int)>;
    using EdgeDropHandler = std::function<void(int, int)>;          // (edge, target node)

    Canvas(wxWindow* parent, SelectHandler onSelect, EnterHandler onEnterHier = nullptr,
           EdgeHandler onSelectEdge = nullptr, EdgeDropHandler onDropEdge = nullptr,
           std::function<void()> onBlank = nullptr)
        : wxPanel(parent, wxID_ANY),
          onSelect_(std::move(onSelect)),
          onEnterHier_(std::move(onEnterHier)),
          onSelectEdge_(std::move(onSelectEdge)),
          onDropEdge_(std::move(onDropEdge)),
          onBlank_(std::move(onBlank)) {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(kBg);
        Bind(wxEVT_PAINT, &Canvas::OnPaint, this);
        Bind(wxEVT_LEFT_DOWN, &Canvas::OnLeftDown, this);
        Bind(wxEVT_LEFT_DCLICK, &Canvas::OnLeftDClick, this);
        Bind(wxEVT_LEFT_UP, &Canvas::OnLeftUp, this);
        Bind(wxEVT_MOTION, &Canvas::OnMotion, this);
        Bind(wxEVT_MOUSEWHEEL, &Canvas::OnWheel, this);
        Bind(wxEVT_MOUSE_CAPTURE_LOST, &Canvas::OnCaptureLost, this);
        Bind(wxEVT_SIZE, [this](wxSizeEvent& e) { Refresh(); e.Skip(); });
    }

    void SetDesign(std::shared_ptr<Design> d) {
        design_ = std::move(d);
        selected_ = -1;
        selEdge_ = -1;
        related_.clear();
        expanded_.clear();
        Fit();
    }

    void Fit() {
        if (!design_) return;
        const wxSize size = GetClientSize();
        zoom_ = std::min(size.x / std::max(design_->width, 1.0),
                         size.y / std::max(design_->height, 1.0));
        zoom_ = std::max(0.2, std::min(zoom_, 2.0));
        pan_ = wxPoint2DDouble(0, 0);
        Refresh();
    }

    void SetZoom(double z) { zoom_ = std::max(0.05, std::min(z, 8.0)); Refresh(); }
    double Zoom() const { return zoom_; }
    int Selected() const { return selected_; }
    const Design* DesignPtr() const { return design_.get(); }

    /// Test hook: run the same drop callback a real mouse release would fire.
    bool SimulateEdgeDrop(int edge, int target) {
        if (edge < 0 || target < 0 || !onDropEdge_) return false;
        onDropEdge_(edge, target);
        return true;
    }

    /// Select a node (index into design->nodes); `center` scrolls it into view.
    void SelectNode(int index, bool center) {
        selected_ = index;
        selEdge_ = -1;
        related_.clear();
        if (design_ && index >= 0 && index < static_cast<int>(design_->nodes.size())) {
            for (const auto& e : design_->edges) {
                if (e.src == index) related_.insert(e.dst);
                if (e.dst == index) related_.insert(e.src);
            }
        }
        if (center) CenterOn(index);
        Refresh();
        if (onSelect_) onSelect_(selected_);
    }

    void CenterOn(int index) {
        if (!design_ || index < 0 || index >= static_cast<int>(design_->nodes.size())) return;
        const Node& n = design_->nodes[static_cast<size_t>(index)];
        const wxSize size = GetClientSize();
        pan_.m_x = size.x / 2.0 - (n.x + n.w / 2.0) * zoom_;
        pan_.m_y = size.y / 2.0 - (n.y + n.h / 2.0) * zoom_;
        Refresh();
    }

    /// 选中一条连线（位级 owner 查询的入口）。
    void SelectEdge(int index) {
        selEdge_ = index;
        selected_ = -1;
        related_.clear();
        Refresh();
        if (onSelectEdge_) onSelectEdge_(selEdge_);
    }
    int SelectedEdge() const { return selEdge_; }

private:
    int HitTestEdge(const wxPoint& screen) const {
        if (!design_) return -1;
        const double tx = (screen.x - pan_.m_x) / zoom_;
        const double ty = (screen.y - pan_.m_y) / zoom_;
        double best = 6.0 / std::max(zoom_, 0.01);   // 屏幕 6px 的容差
        int found = -1;
        for (size_t i = 0; i < design_->edges.size(); ++i) {
            const Edge& e = design_->edges[i];
            for (size_t k = 1; k < e.pts.size(); ++k) {
                const double d = DistToSegment(tx, ty, e.pts[k - 1], e.pts[k]);
                if (d < best) {
                    best = d;
                    found = static_cast<int>(i);
                }
            }
        }
        return found;
    }

    int HitTest(const wxPoint& screen) const {
        if (!design_) return -1;
        const double dx = (screen.x - pan_.m_x) / zoom_;
        const double dy = (screen.y - pan_.m_y) / zoom_;
        for (int i = static_cast<int>(design_->nodes.size()) - 1; i >= 0; --i) {
            const Node& n = design_->nodes[static_cast<size_t>(i)];
            if (dx >= n.x && dx <= n.x + n.w && dy >= n.y && dy <= n.y + n.h) return i;
        }
        return -1;
    }

    void OnPaint(wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(kBg));
        dc.Clear();
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (!gc) return;
        gc->Translate(pan_.m_x, pan_.m_y);
        gc->Scale(zoom_, zoom_);
        if (design_) {
            DrawDesign(gc.get(), *design_, wxString::FromUTF8("RTL: " + design_->name),
                       selected_, &related_, &expanded_);
            // 选中的连线再描一次（比改 DrawDesign 的签名更小的改动）
            if (selEdge_ >= 0 && selEdge_ < static_cast<int>(design_->edges.size())) {
                const Edge& e = design_->edges[selEdge_];
                if (e.pts.size() >= 2) {
                    wxGraphicsPath path = gc->CreatePath();
                    path.MoveToPoint(e.pts[0].m_x, e.pts[0].m_y);
                    for (size_t k = 1; k < e.pts.size(); ++k)
                        path.AddLineToPoint(e.pts[k].m_x, e.pts[k].m_y);
                    gc->SetPen(wxPen(kWireHot, 3));
                    gc->StrokePath(path);
                }
                if (dragEdge_ >= 0) {
                    const double tx = (dragPos_.x - pan_.m_x) / zoom_;
                    const double ty = (dragPos_.y - pan_.m_y) / zoom_;
                    wxGraphicsPath drag = gc->CreatePath();
                    drag.MoveToPoint(e.pts.back().m_x, e.pts.back().m_y);
                    drag.AddLineToPoint(tx, ty);
                    gc->SetPen(wxPen(kWireHot, 2, wxPENSTYLE_SHORT_DASH));
                    gc->StrokePath(drag);
                }
            }
        } else {
            gc->SetFont(wxFontInfo(12), wxColour(120, 120, 120));
            gc->DrawText("File > Open Verilog...  (Ctrl+O)", 40, 40);
        }
    }

    void OnLeftDown(wxMouseEvent& event) {
        SetFocus();   // 键盘焦点离开源码控件，选区不再保持“活动”
        TraceUi("canvas focus=" + std::string(HasFocus() ? "1" : "0"));
        const int hit = HitTest(event.GetPosition());
        if (hit >= 0) {
            SelectNode(hit, false);
            return;
        }
        const int edge = HitTestEdge(event.GetPosition());
        if (edge >= 0) {
            SelectEdge(edge);
            dragEdge_ = edge;           // 按住连线拖到输出端口 = rewire
            dragPos_ = event.GetPosition();
            CaptureMouse();
            return;
        }
        SelectNode(-1, false);
        SelectEdge(-1);
        if (onBlank_) onBlank_();
        panning_ = true;
        panStart_ = event.GetPosition();
        SetCursor(wxCursor(wxCURSOR_SIZING));
        CaptureMouse();
    }

    void OnMotion(wxMouseEvent& event) {
        if (dragEdge_ >= 0) {
            dragPos_ = event.GetPosition();
            Refresh();
            return;
        }
        if (!panning_) return;
        const wxPoint delta = event.GetPosition() - panStart_;
        panStart_ = event.GetPosition();
        pan_.m_x += delta.x;
        pan_.m_y += delta.y;
        Refresh();
    }

    void OnLeftUp(wxMouseEvent& event) {
        if (dragEdge_ >= 0) {
            const int edgeIndex = dragEdge_;
            const int target = HitTest(event.GetPosition());
            dragEdge_ = -1;
            if (HasCapture()) ReleaseMouse();
            SetCursor(wxCursor(wxCURSOR_ARROW));
            Refresh();
            if (target >= 0 && onDropEdge_) onDropEdge_(edgeIndex, target);
            return;
        }
        if (panning_) {
            panning_ = false;
            SetCursor(wxCursor(wxCURSOR_ARROW));
            if (HasCapture()) ReleaseMouse();
        }
    }

    void OnCaptureLost(wxMouseCaptureLostEvent&) {
        dragEdge_ = -1;
        panning_ = false;
        SetCursor(wxCursor(wxCURSOR_ARROW));
        Refresh();
    }

    void OnWheel(wxMouseEvent& event) {
        if (!design_) return;
        const wxPoint pos = event.GetPosition();
        const double before = zoom_;
        const double factor = event.GetWheelRotation() > 0 ? 1.15 : 1.0 / 1.15;
        zoom_ = std::max(0.05, std::min(zoom_ * factor, 8.0));
        // keep the point under the cursor fixed
        pan_.m_x = pos.x - (pos.x - pan_.m_x) * (zoom_ / before);
        pan_.m_y = pos.y - (pos.y - pan_.m_y) * (zoom_ / before);
        Refresh();
    }

    /// Double-click: green hierarchy box = drill into the submodule;
    /// bus node = toggle per-bit line expansion (M1).
    void OnLeftDClick(wxMouseEvent& event) {
        if (!design_) return;
        const int hit = HitTest(event.GetPosition());
        if (hit < 0) return;
        const Node& n = design_->nodes[static_cast<size_t>(hit)];
        if (n.kind == Kind::Hier && onEnterHier_) {
            onEnterHier_(n.type);
            return;
        }
        if ((n.kind == Kind::Reg || n.kind == Kind::Comb) && onEnterCluster_) {
            const std::string rawCell = n.id.rfind("cell:", 0) == 0 ? n.id.substr(5) : n.id;
            onEnterCluster_(rawCell + "\t" + n.type + "\t" + n.name);
            return;
        }
        if (n.width > 1) {
            if (!expanded_.insert(hit).second) expanded_.erase(hit);
            Refresh();
        }
    }

public:
    void SetClusterHandler(std::function<void(const std::string&)> cb) {
        onEnterCluster_ = std::move(cb);
    }

private:
    std::shared_ptr<Design> design_;
    double zoom_ = 1.0;
    wxPoint2DDouble pan_{0, 0};
    int selected_ = -1;
    int selEdge_ = -1;
    std::set<int> related_;
    std::set<int> expanded_;
    bool panning_ = false;
    wxPoint panStart_;
    SelectHandler onSelect_;
    EnterHandler onEnterHier_;
    EdgeHandler onSelectEdge_;
    EdgeDropHandler onDropEdge_;
    std::function<void()> onBlank_;
    std::function<void(const std::string&)> onEnterCluster_;
    int dragEdge_ = -1;
    wxPoint dragPos_;
};

// ---------------------------------------------------------------- tree item data
class NodeItemData : public wxTreeItemData {
public:
    explicit NodeItemData(int index) : index_(index) {}
    int Index() const { return index_; }

private:
    int index_;
};

// ---------------------------------------------------------------- frame
// ------------------------------------------------------- S2 rewire pipeline
static wxString RepoRoot() {
    wxFileName exe(wxStandardPaths::Get().GetExecutablePath());
    wxFileName dir(exe.GetPath(), "");
    wxString path = dir.GetPath();
    for (int depth = 0; depth < 6; ++depth) {
        if (wxFileName::FileExists(path +
                                   "/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/patch.py"))
            return path;
        wxFileName up(path, "");
        up.RemoveLastDir();
        if (up.GetPath() == path) break;
        path = up.GetPath();
    }
    return dir.GetPath();
}

static wxString QuoteArg(const wxString& text) {
    wxString escaped = text;
    escaped.Replace("\"", "\\\"");
    return "\"" + escaped + "\"";
}

/// Phase 7：SEIR 版本缓存目录。键是源码摘要+配置，命中也要重校验，
/// 所以共用目录是安全的；CLI 每次调用会把它裁剪到固定版本数。
static wxString SeirCacheDir() {
    const wxString path = wxFileName::GetTempDir() + wxFILE_SEP_PATH + "rtlviewer-seir-cache";
    if (!wxFileName::DirExists(path))
        wxFileName::Mkdir(path, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL);
    return path;
}

/// 候选补丁的上下文：网表、AST、索引与工作目录。
struct PatchContext {
    wxString netlist;
    wxString ast;
    wxString map;
    wxString runDir;
};

static bool PreparePatchContext(const std::string& netlistText, const wxString& sourcePath,
                                const wxString& top, const wxString& workdir,
                                PatchContext* context, std::string* error) {
    const wxString root = RepoRoot();
    const wxString engine = root + "/build-local/rtl-engine/rtl-engine.exe";
    const wxString rtlSync = root + "/build-local/rtl-sync/rtl-sync.exe";
    if (!wxFileName::Mkdir(workdir, 0777, wxPATH_MKDIR_FULL)) {
        if (error) *error = "cannot create workdir";
        return false;
    }
    context->netlist = workdir + "/netlist.json";
    context->ast = workdir + "/astmap.json";
    context->map = workdir + "/map.json";
    context->runDir = workdir + "/run";
    {
        std::ofstream out(context->netlist.ToStdString(), std::ios::binary);
        out << netlistText;
        if (!out) {
            if (error) *error = "cannot write netlist";
            return false;
        }
    }
    wxArrayString output;
    wxString cmd = QuoteArg(engine) + " --astmap " + QuoteArg(sourcePath) + " " +
                   QuoteArg(top) + " " + QuoteArg(context->ast);
    if (wxExecute(cmd, output, wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE) != 0) {
        if (error) *error = "astmap failed";
        return false;
    }
    cmd = QuoteArg(rtlSync) + " index " + QuoteArg(context->netlist) + " --source " +
          QuoteArg(sourcePath) + " --out " + QuoteArg(context->map) + " --strict";
    output.Clear();
    if (wxExecute(cmd, output, wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE) != 0) {
        if (error) *error = "index failed";
        return false;
    }
    return true;
}

static wxString BuildPatchCommand(const PatchContext& context, const wxString& sourcePath,
                                  const wxString& top, const wxString& intentArgs) {
    const wxString root = RepoRoot();
    const wxString patchPy = root + "/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/patch.py";
    return "python -X utf8 " + QuoteArg(patchPy) + " --source " + QuoteArg(sourcePath) +
           " --netlist " + QuoteArg(context.netlist) + " --astmap " + QuoteArg(context.ast) +
           " --map " + QuoteArg(context.map) + " " + intentArgs + " --module " +
           QuoteArg(top) + " --workdir " + QuoteArg(context.runDir) + " --json";
}

static bool RunPatchCommand(const PatchContext& context, const wxString& sourcePath,
                            const wxString& top, const wxString& intentArgs,
                            std::string* error, std::string* resultJson) {
    const wxString cmd = BuildPatchCommand(context, sourcePath, top, intentArgs);
    wxArrayString output;
    const int code = wxExecute(cmd, output, wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE);
    wxString message;
    for (size_t i = 0; i < output.GetCount(); ++i) message += output[i] + "\n";
    if (code != 0) {
        if (error) *error = message.Right(1600).ToStdString();
        return false;
    }
    if (resultJson) *resultJson = message.ToStdString();
    return true;
}

static bool RunPatchPipeline(const std::string& netlistText, const wxString& sourcePath,
                             const wxString& top, const wxString& intentArgs,
                             const wxString& workdir,
                             std::string* error, std::string* resultJson) {
    PatchContext context;
    if (!PreparePatchContext(netlistText, sourcePath, top, workdir, &context, error))
        return false;
    return RunPatchCommand(context, sourcePath, top, intentArgs, error, resultJson);
}

/// 用 lift.py 列出候选 site（多候选时让用户在面板里选，而不是静默取首个）。
static bool ListPatchSites(const PatchContext& context, const wxString& sourcePath,
                           const wxString& top, const wxString& liftArgs, json* doc,
                           std::string* error) {
    const wxString root = RepoRoot();
    const wxString liftPy = root + "/Lab_Bear2/RTL_Viewer_Bear2/tools/rtl-edit/lift.py";
    wxString cmd = "python -X utf8 " + QuoteArg(liftPy) + " --source " +
                   QuoteArg(sourcePath) + " --netlist " + QuoteArg(context.netlist) +
                   " --astmap " + QuoteArg(context.ast) + " --map " + QuoteArg(context.map) +
                   " " + liftArgs + " --module " + QuoteArg(top) + " --json";
    wxArrayString output;
    const int code = wxExecute(cmd, output, wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE);
    wxString message;
    for (size_t i = 0; i < output.GetCount(); ++i) message += output[i] + "\n";
    std::string jsonLine;
    std::istringstream stream(message.ToStdString());
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line[0] == '{') { jsonLine = line; break; }
    }
    *doc = json::parse(jsonLine, nullptr, false);
    if (code != 0 || doc->is_discarded()) {
        if (error) *error = message.Right(800).ToStdString();
        return false;
    }
    return true;
}


// ---------------------------------------------------------------- candidates
class CandidateDialog : public wxDialog {
public:
    CandidateDialog(wxWindow* parent, const json& doc, const wxString& title,
                    const std::string& sourceBytes)
        : wxDialog(parent, wxID_ANY, title, wxDefaultPosition, wxSize(1040, 680),
                   wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
          doc_(doc), sourceBytes_(sourceBytes) {
        auto* sizer = new wxBoxSizer(wxVERTICAL);
        list_ = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, wxSize(-1, 260),
                               wxLC_REPORT | wxLC_SINGLE_SEL);
        list_->InsertColumn(0, "#", wxLIST_FORMAT_RIGHT, 36);
        list_->InsertColumn(1, "ID", 60);
        list_->InsertColumn(2, "Site", 150);
        list_->InsertColumn(3, "Gate", 330);
        list_->InsertColumn(4, "Note", 420);
        const auto& candidates = doc_.value("candidates", json::array());
        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto& c = candidates[i];
            accepted_.push_back(c.value("accepted", false));
            const long row = list_->InsertItem(static_cast<long>(i),
                                               wxString::Format("%d", static_cast<int>(i)));
            list_->SetItem(row, 1, wxString::FromUTF8(c.value("id", std::string())));
            list_->SetItem(row, 2, SiteText(c));
            list_->SetItem(row, 3, GateText(c));
            list_->SetItem(row, 4, wxString::FromUTF8(c.value("note", std::string())));
        }
        sizer->Add(list_, 0, wxEXPAND | wxALL, 8);
        detail_ = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize,
                                 wxTE_MULTILINE | wxTE_READONLY | wxTE_RICH2);
        sizer->Add(detail_, 1, wxEXPAND | wxALL, 8);
        auto* buttons = new wxBoxSizer(wxHORIZONTAL);
        apply_ = new wxButton(this, wxID_APPLY, "Apply selected");
        auto* close = new wxButton(this, wxID_CANCEL, "Close");
        buttons->AddStretchSpacer();
        buttons->Add(apply_, 0, wxRIGHT, 8);
        buttons->Add(close);
        sizer->Add(buttons, 0, wxEXPAND | wxALL, 8);
        SetSizer(sizer);
        apply_->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ApplySelected(); });
        list_->Bind(wxEVT_LIST_ITEM_SELECTED,
                    [this](wxListEvent& e) { ShowDetail(e.GetIndex()); });
        list_->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent& e) {
            if (e.GetIndex() >= 0 && e.GetIndex() < static_cast<int>(accepted_.size()) &&
                accepted_[e.GetIndex()])
                EndModal(wxID_OK);
        });
        if (!candidates.empty()) {
            list_->SetItemState(0, wxLIST_STATE_SELECTED, wxLIST_STATE_SELECTED);
            ShowDetail(0);
        }
    }

    int Selected() const {
        return list_->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
    }

private:
    static wxString SiteText(const json& c) {
        if (c.contains("scope") && c["scope"].is_object()) {
            const auto& span = c["scope"].value("statement_span", json::array());
            if (span.size() == 2)
                return wxString::Format("%s @ %d..%d",
                                        wxString::FromUTF8(c.value("strategy", std::string())),
                                        span[0].get<int>(), span[1].get<int>());
        }
        return wxString::FromUTF8(c.value("strategy", std::string()));
    }

    static wxString GateText(const json& c) {
        const auto& v = c.contains("validation") && c["validation"].is_object()
                            ? c["validation"] : json::object();
        if (!v.value("checked", false))
            return "UNCHECKED: " + wxString::FromUTF8(v.value("reason", std::string()));
        wxString text = wxString::Format(
            "intent=%s frame=%s", v.value("intent_ok", false) ? "ok" : "FAIL",
            v.value("frame_ok", false) ? "ok" : "FAIL");
        if (v.contains("proof") && v["proof"].is_object())
            text += wxString::Format("  %s/%s",
                                     wxString::FromUTF8(v["proof"].value("mode", std::string())),
                                     wxString::FromUTF8(v["proof"].value("status", std::string())));
        if (!v.value("intent_ok", false))
            text += "  " + wxString::FromUTF8(v.value("reason", std::string())).Left(80);
        return text;
    }

    void ShowDetail(int index) {
        const auto& candidates = doc_.value("candidates", json::array());
        if (index < 0 || index >= static_cast<int>(candidates.size())) return;
        const auto& c = candidates[index];
        std::string text = "== DIFF ==\n";
        for (const auto& edit : c.value("edits", json::array())) {
            const size_t s = edit.value("start", 0), e = edit.value("end", 0);
            std::string original;
            if (s < sourceBytes_.size() && e <= sourceBytes_.size() && e >= s)
                original = sourceBytes_.substr(s, e - s);
            text += "@@ byte " + std::to_string(s) + ".." + std::to_string(e) + "\n";
            text += "- " + original + "\n";
            text += "+ " + edit.value("replacement", std::string()) + "\n";
        }
        const auto& validation = c.contains("validation") && c["validation"].is_object()
                                     ? c["validation"] : json::object();
        text += "\n== GATE ==\n";
        text += "checked=" + std::string(validation.value("checked", false) ? "true" : "false") +
                " intent=" + (validation.value("intent_ok", false) ? "ok" : "FAIL") +
                " frame=" + (validation.value("frame_ok", false) ? "ok" : "FAIL") + "\n";
        if (validation.contains("proof")) text += "proof: " + validation["proof"].dump(2) + "\n";
        if (validation.contains("reason") && !validation["reason"].get<std::string>().empty())
            text += "reason: " + validation["reason"].get<std::string>() + "\n";
        text += "\n== IMPACT ==\n";
        if (doc_.contains("target") && doc_["target"].is_object())
            text += doc_["target"].value("impact", json::object()).dump(2) + "\n";
        text += "\n== SCOPE / REMAP ==\n";
        text += "scope: " + c.value("scope", json::object()).dump() + "\n";
        text += "remap: " + c.value("remap", json::object()).dump() + "\n";
        text += "\n== RAW CANDIDATE ==\n" + c.dump(2);
        if (text.size() > 16000) text = text.substr(0, 16000) + "\n... (truncated)";
        detail_->SetValue(wxString::FromUTF8(text));
    }

    void ApplySelected() {
        const int index = Selected();
        if (index < 0 || index >= static_cast<int>(accepted_.size()) || !accepted_[index]) {
            wxMessageBox("Select an accepted candidate first.", "Candidates",
                         wxOK | wxICON_INFORMATION, this);
            return;
        }
        EndModal(wxID_OK);
    }

    json doc_;
    std::string sourceBytes_;
    std::vector<bool> accepted_;
    wxListCtrl* list_ = nullptr;
    wxTextCtrl* detail_ = nullptr;
    wxButton* apply_ = nullptr;
};

class Frame : public wxFrame {
public:
    Frame() : wxFrame(nullptr, wxID_ANY, "RTL Viewer (yosys)", wxDefaultPosition, wxSize(1360, 860)) {
        TraceUi("frame-start");
        auto* menu = new wxMenuBar;
        auto* file = new wxMenu;
        file->Append(wxID_OPEN, "&Open Verilog...\tCtrl+O");
        file->Append(wxID_REFRESH, "&Reload\tF5");
        file->Append(idSaveSource, "&Save Source\tCtrl+S");
        file->Append(idEditBuffer, "Edit &Unsaved Buffer...");
        file->Append(idDiscardBuffer, "Discard Unsaved Buffer");
        file->Append(idCancelBuild, "Cancel &Build\tEsc");
        file->AppendSeparator();
        file->Append(idExportPng, "&Export PNG...\tCtrl+E");
        file->AppendSeparator();
        file->Append(idOpenRtlProject, "Open Multi-RTL &Project...");
        file->Append(idImportRtlFiles, "&Import RTL Files (Multi-RTL)...");
        file->Append(idImportFilelist, "Import .&f Filelist (Multi-RTL)...");
        file->AppendSeparator();
        file->Append(wxID_EXIT, "E&xit");
        menu->Append(file, "&File");

        auto* edit = new wxMenu;
        edit->Append(idFocusSource, "Focus &Source Editor\tCtrl+L");
        edit->Append(idSeirReplaceOp, "SEIR: Replace &Operator...\tCtrl+Shift+R");
        edit->AppendSeparator();
        edit->Append(idUndo, "&Undo\tCtrl+Z");
        edit->Append(idRedo, "&Redo\tCtrl+Y");
        edit->AppendSeparator();
        edit->Append(idReplaceOp, "Replace &Operator...");
        menu->Append(edit, "&Edit");

        auto* view = new wxMenu;
        view->Append(wxID_ZOOM_IN, "Zoom &In\tCtrl++");
        view->Append(wxID_ZOOM_OUT, "Zoom &Out\tCtrl+-");
        view->Append(wxID_ZOOM_100, "&Fit");
        view->AppendSeparator();
        view->Append(idUp, "&Up One Level\tAlt+Up");
        view->AppendSeparator();
        view->Append(idFind, "&Find...\tCtrl+F");
        view->Append(idNextSpan, "Next Source &Candidate\tCtrl+]");
        view->Append(idSeirView, "Load &SEIR Projection (read-only)\tCtrl+Shift+E");
        menu->Append(view, "&View");
        SetMenuBar(menu);

        split_ = new wxSplitterWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                      wxSP_LIVE_UPDATE | wxSP_THIN_SASH);
        tree_ = new wxTreeCtrl(split_, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                               wxTR_DEFAULT_STYLE | wxTR_SINGLE | wxTR_HIDE_ROOT);
        // 右侧：上=图（分页），下=源码面板（图码双向同步，P2）
        rightSplit_ = new wxSplitterWindow(split_, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                           wxSP_LIVE_UPDATE | wxSP_THIN_SASH);
        book_ = new wxNotebook(rightSplit_, wxID_ANY);
        canvas_ = new Canvas(book_, [this](int index) {
            SyncTreeToSelection(index);
            SyncSourceToSelection(index);
        }, [this](const std::string& type) { EnterModule(type); },
        [this](int index) { SyncEdgeInfo(index); },
        [this](int edge, int node) { RewireToPort(edge, node); },
        [this] {
            if (sourceCtrl_) sourceCtrl_->SetSelection(0, 0);
        });
        canvas_->SetClusterHandler([this](const std::string& cellType) {
            EnterEditableCluster(cellType);
        });
        fsmCanvas_ = new FsmCanvas(book_);
        techmapCanvas_ = new Canvas(book_, [](int) {}, nullptr, nullptr);
        seirCanvas_ = new Canvas(book_, [this](int index) { SyncSeirSource(index); },
                                 nullptr, nullptr,
                                 [this](int edge, int target) { OnSeirEdgeDrop(edge, target); });
        book_->AddPage(canvas_, "RTL", true);
        book_->AddPage(fsmCanvas_, "State Machine");
        book_->AddPage(techmapCanvas_, "Technology Map");
        book_->AddPage(seirCanvas_, "SEIR (read-only)");
        // U5.8: the fragment library, re-checked entry by entry on open.
        libraryPanel_ = new SgLibraryPanel(book_);
        book_->AddPage(libraryPanel_, "Library");
#if defined(RTLVIEWER_ENABLE_WORKBENCH)
        rtlProjectService_ = std::make_unique<eda::rtl::RtlProjectService>();
        workbenchPanel_ = new sigflow::workbench::RtlWorkbenchPanel(book_);
        workbenchPanel_->SetProjectService(rtlProjectService_.get());
        workbenchPanel_->SetSourceNavigateCallback(
            [this](const std::string& absFilePath, uint32_t line, uint32_t byteOffset) {
                if (!sourceCtrl_ || absFilePath.empty()) return;
                std::ifstream in(fs::u8path(absFilePath), std::ios::binary);
                if (!in) return;
                std::string text((std::istreambuf_iterator<char>(in)), {});
                sourceEditGuard_ = true;
                sourceCtrl_->SetValue(wxString::FromUTF8(text));
                sourceEditGuard_ = false;
                if (sourceInfo_) {
                    sourceInfo_->SetLabel(wxString::FromUTF8(
                        absFilePath + ":" + std::to_string(line)));
                }
                const long pos = static_cast<long>(std::min<std::size_t>(byteOffset, text.size()));
                sourceCtrl_->SetInsertionPoint(pos);
                sourceCtrl_->ShowPosition(pos);
            });
        book_->AddPage(workbenchPanel_, "Workbench (Multi-RTL & Sim)");
#endif
        // Auto-load the library that sits next to the working directory, so the page
        // is useful on open instead of empty until someone presses a button.
        {
            wxFileName cwdLibrary(wxGetCwd(), "fragment-library.json");
            if (cwdLibrary.FileExists())
                libraryPanel_->Load(cwdLibrary.GetFullPath().ToStdString());
        }
        book_->Bind(wxEVT_NOTEBOOK_PAGE_CHANGED, [this](wxBookCtrlEvent& event) {
            if (event.GetEventObject() == book_ && book_->GetCurrentPage() == seirCanvas_)
                CheckSeirSourceFreshness();
            event.Skip();
        });

        sourcePanel_ = new wxPanel(rightSplit_, wxID_ANY);
        auto* sourceSizer = new wxBoxSizer(wxVERTICAL);
        sourceInfo_ = new wxStaticText(sourcePanel_, wxID_ANY, "No source loaded");
        sourceInfo_->SetFont(wxFontInfo(9));
        sourceCtrl_ = new wxTextCtrl(sourcePanel_, wxID_ANY, "", wxDefaultPosition, wxDefaultSize,
                                     wxTE_MULTILINE | wxTE_DONTWRAP | wxHSCROLL);
        sourceCtrl_->SetEditable(true);
        sourceCtrl_->Bind(wxEVT_SET_FOCUS, [this](wxFocusEvent& event) {
            highlightTimer_.Stop();
            SetStatusText("Source editor focused: type to edit; Ctrl+S saves");
            event.Skip();
        });
        sourceCtrl_->Bind(wxEVT_TEXT, &Frame::OnSourceEdited, this);
        sourceCtrl_->SetFont(wxFontInfo(10).Family(wxFONTFAMILY_TELETYPE));
        sourceSizer->Add(sourceInfo_, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 6);
        sourceSizer->Add(sourceCtrl_, 1, wxEXPAND | wxALL, 6);
        sourcePanel_->SetSizer(sourceSizer);

        rightSplit_->SplitHorizontally(book_, sourcePanel_, -260);
        rightSplit_->SetMinimumPaneSize(120);
        split_->SplitVertically(tree_, rightSplit_, 280);
        split_->SetMinimumPaneSize(160);
        book_->Bind(wxEVT_NOTEBOOK_PAGE_CHANGED, &Frame::OnPageChanged, this);
        sourceCtrl_->Bind(wxEVT_LEFT_UP, &Frame::OnSourceCursor, this);
        staleTimer_.SetOwner(this, idStaleTimer);
        buildTimer_.SetOwner(this, idBuildTimer);
        Bind(wxEVT_TIMER, &Frame::OnStaleTimer, this, idStaleTimer);
        Bind(wxEVT_TIMER, &Frame::OnBuildTimer, this, idBuildTimer);
        Bind(wxEVT_END_PROCESS, &Frame::OnBuildFinished, this, idBuildProcess);
        staleTimer_.Start(1200);

        CreateStatusBar();
        SetStatusText("Open a .v file to synthesize with yosys");

        Bind(wxEVT_MENU, &Frame::OnOpen, this, wxID_OPEN);
        Bind(wxEVT_MENU, &Frame::OnReload, this, wxID_REFRESH);
        Bind(wxEVT_MENU, &Frame::OnEditBuffer, this, idEditBuffer);
        Bind(wxEVT_MENU, &Frame::OnSaveSource, this, idSaveSource);
        RecoverTransactions();
        Bind(wxEVT_MENU, &Frame::OnReplaceOp, this, idReplaceOp);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) {
            if (!sourceCtrl_) return;
            sourceCtrl_->SetFocus();
            const long pos = sourceCtrl_->GetInsertionPoint();
            sourceCtrl_->SetSelection(pos, pos);
            SetStatusText("Source editor focused: type to edit; Ctrl+S saves");
        }, idFocusSource);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { UndoEdit(); }, idUndo);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { RedoEdit(); }, idRedo);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { NextSourceCandidate(); }, idNextSpan);
        Bind(wxEVT_MENU, &Frame::OnSeirView, this, idSeirView);
        Bind(wxEVT_MENU, &Frame::OnSeirReplaceOp, this, idSeirReplaceOp);
        editTimer_.SetOwner(this, idEditTimer);
        Bind(wxEVT_TIMER, &Frame::OnEditTimer, this, idEditTimer);
        highlightTimer_.SetOwner(this, idHighlightTimer);
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
            if (sourceCtrl_ && !sourceCtrl_->HasFocus()) sourceCtrl_->SetSelection(0, 0);
        }, idHighlightTimer);
        Bind(wxEVT_END_PROCESS, &Frame::OnPatchFinished, this, idPatchProcess);
        Bind(wxEVT_MENU, &Frame::OnDiscardBuffer, this, idDiscardBuffer);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { CancelPatch(); CancelBuild(); }, idCancelBuild);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { Close(false); }, wxID_EXIT);
        Bind(wxEVT_MENU, &Frame::OnOpenRtlProject, this, idOpenRtlProject);
        Bind(wxEVT_MENU, &Frame::OnImportRtlFiles, this, idImportRtlFiles);
        Bind(wxEVT_MENU, &Frame::OnImportFilelist, this, idImportFilelist);
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
            if (!draftPath_.empty() && event.CanVeto() &&
                wxMessageBox("An unsaved source buffer will be lost. Close anyway?",
                             "Unsaved buffer", wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION, this) != wxYES) {
                event.Veto();
                return;
            }
            event.Skip();
        });
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { canvas_->SetZoom(canvas_->Zoom() * 1.25); }, wxID_ZOOM_IN);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { canvas_->SetZoom(canvas_->Zoom() / 1.25); }, wxID_ZOOM_OUT);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { canvas_->Fit(); }, wxID_ZOOM_100);
        Bind(wxEVT_MENU, &Frame::OnFind, this, idFind);
        Bind(wxEVT_MENU, &Frame::OnExportPng, this, idExportPng);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { GoUpLevel(); }, idUp);
        tree_->Bind(wxEVT_TREE_SEL_CHANGED, &Frame::OnTreeSelection, this);
    }

    ~Frame() override {
        CancelPatch();
        buildTimer_.Stop();
        staleTimer_.Stop();
        selfTestTimer_.Stop();
        for (auto& job : buildJobs_) {
            wxKill(job.first, wxSIGKILL, nullptr, wxKILL_CHILDREN);
            job.second->Detach();
            // A pending wxExecute notification still owns the handler pointer.
            // Detached wxProcess deletes itself when OnTerminate runs.
            job.second.release();
        }
        // A nested close event may occur while wxProcess is dispatching its
        // termination event. Let the OS reclaim completed handlers at exit.
        for (auto& process : completedJobs_) process.release();
        if (!pendingEditBackup_.empty()) RollbackPendingEdit();
    }

    void SetExtraSources(const std::vector<wxString>& extras) { extraSources_ = extras; }

    // Exercise the actual asynchronous Frame pipeline against disposable files.
    void StartIntegrationSelfTest(const wxString& directory, const wxString& report) {
        selfTest_ = true;
        selfTestDirectory_ = directory;
        selfTestReport_ = report;
        selfTestStarted_ = std::chrono::steady_clock::now();
        selfTestTimer_.SetOwner(this, idSelfTestTimer);
        Bind(wxEVT_TIMER, &Frame::OnSelfTestTimer, this, idSelfTestTimer);
        selfTestTimer_.Start(50);
        Load(directory + "/buffer.v");
    }
    // Real-frame acceptance: load -> SEIR projection -> external edit -> stale click.
    /// Drag/rewire self-test: same frame and timer, but phase 1 performs a wire
    /// drop instead of the operator replace the other self-test uses.
    void StartSeirDragSelfTest(const wxString& file, const wxString& report) {
        seirDragTest_ = true;
        StartSeirSelfTest(file, report);
    }

    void StartSeirSelfTest(const wxString& file, const wxString& report) {
        seirTest_ = true;
        seirTestFile_ = file;
        seirTestReport_ = report;
        seirTestStarted_ = std::chrono::steady_clock::now();
        std::ifstream in(fs::u8path(file.ToStdString()), std::ios::binary);
        seirTestOriginal_.assign(std::istreambuf_iterator<char>(in),
                                 std::istreambuf_iterator<char>());
        seirTestTimer_.SetOwner(this, idSeirTestTimer);
        Bind(wxEVT_TIMER, &Frame::OnSeirTestTimer, this, idSeirTestTimer);
        seirTestTimer_.Start(100);
        Load(file);
    }

    void EndSeirTest(const std::string& result, int code) {
        seirTestTimer_.Stop();
        std::ofstream report(seirTestReport_.ToStdString(), std::ios::binary);
        report << result << '\n';
        report.close();
        std::exit(code);
    }

    void OnSeirTestTimer(wxTimerEvent&) {
        const auto elapsed = std::chrono::steady_clock::now() - seirTestStarted_;
        if (elapsed > std::chrono::seconds(90))
            EndSeirTest("FAIL seir self-test timeout", 1);
        if (seirTest_) {
            std::ofstream trace((seirTestReport_ + ".trace").ToStdString(), std::ios::app);
            trace << "timer phase=" << seirTestPhase_ << " build=" << activeBuild_ << "\n";
        }
        if (activeBuild_ || seirProjecting_) return;
        const auto path = fs::u8path(seirTestFile_.ToStdString());
        if (seirTestPhase_ == 0) {
            if (!hasSourceMap_ || !canvas_->DesignPtr()) {
                // Retry on elapsed time, not a fixed tick count: a cold Yosys
                // build under load can take seconds, and a count-based budget
                // made this self-test fail intermittently on a busy machine.
                if (elapsed < std::chrono::seconds(25)) {
                    ++seirTestRetries_;
                    Load(seirTestFile_);
                    return;
                }
                EndSeirTest("FAIL seir initial build: " +
                            std::string(GetStatusBar()->GetStatusText().ToUTF8()), 1);
            }
            seirTestRetries_ = 0;
            seirTestPhase_ = 1;
            wxCommandEvent event(wxEVT_MENU, idSeirView);
            OnSeirView(event);
            return;
        }
        if (seirTestPhase_ == 1 && seirDragTest_) {
            // Pick the wire from input port a into the operator and drop it on
            // input port b: the read of `a` must become a read of `b`.
            const Design& design = *seirCanvas_->DesignPtr();
            int edgeIndex = -1;
            int targetIndex = -1;
            for (size_t i = 0; i < design.edges.size(); ++i) {
                const Edge& candidate = design.edges[i];
                if (candidate.src < 0 || candidate.dst < 0) continue;
                if (design.nodes[static_cast<size_t>(candidate.src)].kind != Kind::InPort)
                    continue;
                edgeIndex = static_cast<int>(i);
                break;
            }
            if (edgeIndex < 0)
                EndSeirTest("FAIL drag: no port-to-operator wire", 1);
            const std::string from =
                design.nodes[static_cast<size_t>(design.edges[edgeIndex].src)].name;
            for (size_t i = 0; i < design.nodes.size(); ++i) {
                if (design.nodes[i].kind != Kind::InPort) continue;
                if (design.nodes[i].name != from) {
                    targetIndex = static_cast<int>(i);
                    break;
                }
            }
            if (targetIndex < 0)
                EndSeirTest("FAIL drag: no second input port to drop on", 1);
            seirDragFrom_ = from;
            seirDragTo_ = design.nodes[static_cast<size_t>(targetIndex)].name;
            // The drop applies a plan, which reloads and may pump events; mark
            // the projection busy and advance the phase first so a re-entrant
            // timer tick cannot start a second drop.
            seirTestPhase_ = 7;
            seirProjecting_ = true;
            if (!seirCanvas_->SimulateEdgeDrop(edgeIndex, targetIndex))
                EndSeirTest("FAIL drag: canvas has no drop handler", 1);
            seirProjecting_ = false;
            return;
        }
        if (seirTestPhase_ == 1) {
            {
                std::ofstream trace((seirTestReport_ + ".trace").ToStdString(), std::ios::app);
                trace << "phase1 design=" << (seirCanvas_->DesignPtr() ? "1" : "0")
                      << " stale=" << (seirStale_ ? "1" : "0")
                      << " status=[" << GetStatusBar()->GetStatusText().ToStdString() << "]\n";
            }
            if (!seirCanvas_->DesignPtr() || seirStale_ ||
                !GetStatusBar()->GetStatusText().Contains("SEIR read-only"))
                EndSeirTest("FAIL seir projection load", 1);
            std::ofstream external(path, std::ios::binary | std::ios::app);
            external << "\n// external edit\n";
            external.close();
            if (!external) EndSeirTest("FAIL seir external edit", 1);
            seirTestPhase_ = 2;
            return;
        }
        auto readFile = [](const fs::path& file) {
            std::ifstream in(file, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in),
                               std::istreambuf_iterator<char>());
        };
        if (seirTestPhase_ == 2) {
            CheckSeirSourceFreshness();
            if (!seirStale_ || !GetStatusBar()->GetStatusText().Contains("stale"))
                EndSeirTest("FAIL seir external change not marked stale", 1);
            SyncSeirSource(0);
            if (!GetStatusBar()->GetStatusText().Contains("stale"))
                EndSeirTest("FAIL stale SEIR node still located", 1);
            std::ofstream restore(path, std::ios::binary | std::ios::trunc);
            restore << seirTestOriginal_;
            restore.close();
            seirTestPhase_ = 3;
            Load(seirTestFile_);
            return;
        }
        if (seirTestPhase_ == 3) {
            if (readFile(path) != seirTestOriginal_)
                EndSeirTest("FAIL seir restore", 1);
            wxCommandEvent viewEvent(wxEVT_MENU, idSeirView);
            OnSeirView(viewEvent);
            seirTestPhase_ = 4;
            return;
        }
        if (seirTestPhase_ == 4) {
            seirProjecting_ = true;
            if (!seirCanvas_->DesignPtr() || seirStale_)
                EndSeirTest("FAIL seir reload after external edit", 1);
            int operatorIndex = -1;
            std::string semantic;
            const auto& nodes = seirCanvas_->DesignPtr()->nodes;
            for (size_t i = 0; i < nodes.size(); ++i) {
                if (nodes[i].type != "operator") continue;
                const auto found = seirOrigins_.find(nodes[i].subject);
                if (found != seirOrigins_.end() && !found->second.semantic.empty()) {
                    operatorIndex = static_cast<int>(i);
                    semantic = found->second.semantic;
                    break;
                }
            }
            if (operatorIndex < 0)
                EndSeirTest("FAIL no SEIR operator node", 1);
            seirCanvas_->SelectNode(operatorIndex, true);
            const wxString planPath = seirTestReport_ + ".plan.json";
            const wxString script = RepoRoot() +
                "/Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/seir_edit_cli.py";
            const wxString cmd = "python -X utf8 " + QuoteArg(script) +
                " --source " + QuoteArg(seirTestFile_) + " --top " +
                QuoteArg(wxString::FromUTF8(seirCanvas_->DesignPtr()->name)) +
                " --target-expr " + QuoteArg(wxString::FromUTF8(semantic)) +
                " --new-op - --out " + QuoteArg(planPath) +
                " --cache-dir " + QuoteArg(SeirCacheDir());
            wxArrayString output;
            const int code = wxExecute(cmd, output, wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE);
            std::ifstream in(fs::u8path(planPath.ToStdString()), std::ios::binary);
            json planDoc = json::parse(in, nullptr, false);
            if (code != 0 || planDoc.is_discarded() || !planDoc.value("ok", false))
                EndSeirTest("FAIL seir edit plan", 1);
            wxString applyError;
            if (!ApplySeirPlanDoc(planDoc, &applyError))
                EndSeirTest("FAIL seir apply: " + std::string(applyError.ToUTF8()), 1);
            seirProjecting_ = false;
            seirTestPhase_ = 5;
            return;
        }
        if (seirTestPhase_ == 5) {
            if (readFile(path) == seirTestOriginal_ ||
                readFile(path).find("a - b") == std::string::npos)
                EndSeirTest("FAIL seir applied source not rebuilt", 1);
            UndoEdit();
            seirTestPhase_ = 6;
            return;
        }
        if (seirTestPhase_ == 6) {
            if (readFile(path) != seirTestOriginal_)
                EndSeirTest("FAIL seir undo did not restore source", 1);
            EndSeirTest("PASS seir projection, external/stale, select/apply/rebuild/undo", 0);
        }
        if (seirTestPhase_ == 7) {
            const std::string applied = readFile(path);
            const std::string expectedFrom = " " + seirDragFrom_ + " + ";
            const std::string expectedTo = " " + seirDragTo_ + " + ";
            if (applied == seirTestOriginal_)
                EndSeirTest("FAIL drag: source unchanged after the drop; status=[" +
                            std::string(GetStatusBar()->GetStatusText().ToUTF8()) +
                            "] stale=" + (seirStale_ ? "1" : "0"), 1);
            if (applied.find(expectedFrom) != std::string::npos)
                EndSeirTest("FAIL drag: old signal still read", 1);
            if (applied.find(expectedTo) == std::string::npos)
                EndSeirTest("FAIL drag: new signal not in the expression", 1);
            UndoEdit();
            seirTestPhase_ = 8;
            return;
        }
        if (seirTestPhase_ == 8) {
            if (readFile(path) != seirTestOriginal_)
                EndSeirTest("FAIL drag undo did not restore source", 1);
            EndSeirTest("PASS seir wire drag: drop -> checked plan -> apply -> undo", 0);
        }
    }

    void SetProjectOptions(const std::string& top, const std::vector<std::string>& includes,
                           const std::vector<std::string>& defines, long timeoutMs = 300000) {
        projectTop_ = top;
        projectIncludes_ = includes;
        projectDefines_ = defines;
        buildTimeoutMs_ = std::max(100L, timeoutMs);
    }

    void Load(const wxString& path) {
        CancelPatch();
        if (!CancelBuild()) return;
        // U5.8: a library that ships beside the source is loaded into the panel, so the
        // page reflects this project instead of whatever the working directory held.
        if (libraryPanel_) {
            wxFileName beside(path);
            wxFileName library(beside.GetPath(), "fragment-library.json");
            if (library.FileExists()) {
                libraryPanel_->Load(library.GetFullPath().ToStdString());
                // A project that ships a library opens on that page: the user asked
                // about this project, and its templates are part of the answer.  The
                // page index is checked because a notebook that has not finished
                // building reports -1 and selecting that is not a page change.
                if (book_ != nullptr) {
                    const int page = book_->FindPage(libraryPanel_);
                    if (page != wxNOT_FOUND) book_->SetSelection(page);
                }
            }
        }
        sigflow::sync::SourceSet baseline;
        std::vector<wxString> paths{path};
        paths.insert(paths.end(), extraSources_.begin(), extraSources_.end());
        for (const auto& source : paths) {
            std::string err;
            auto snap = sigflow::sync::Snapshot::Load(source.ToStdString(wxConvUTF8), &err);
            if (!err.empty()) { SetStatusText("Cannot read source: " + wxString::FromUTF8(err)); return; }
            baseline.Add(std::move(snap));
        }
        pendingSignature_ = sigflow::sync::SignatureOf(baseline);
        pendingPaths_ = paths;
        pendingPath_ = path;
        static unsigned long counter = 0;
        const fs::path dir = fs::temp_directory_path() /
            ("rtlviewer-job-" + std::to_string(wxGetProcessId()) + "-" + std::to_string(++counter));
        std::error_code ec;
        if (!fs::create_directories(dir, ec) || ec) { SetStatusText("Cannot create build directory"); return; }
        pendingResult_ = dir / "result.json";
        pendingDraft_ = !draftPath_.empty() && sigflow::sync::SamePath(path.ToStdString(wxConvUTF8), draftPath_);
        pendingDraftBytes_ = pendingDraft_ ? draftBytes_ : std::string();
        wxString command;
        if (pendingDraft_) {
            const auto engine = FindRtlEngine();
            if (engine.empty()) { SetStatusText("rtl-engine executable not found"); return; }
            json request = {{"top", projectTop_}, {"defines", projectDefines_},
                            {"include_dirs", projectIncludes_}, {"use_frozen_includes", true},
                            {"sources", json::array()}, {"frozen_includes", json::array()}};
            for (const auto& source : paths) {
                const auto parent = fs::path(source.wc_str()).parent_path();
                if (!parent.empty()) request["include_dirs"].push_back(wxString(parent.wstring()).ToStdString(wxConvUTF8));
            }
            for (const auto& source : baseline.files()) {
                const bool isDraft = sigflow::sync::SamePath(source.path, draftPath_);
                const std::string contents = isDraft ? pendingDraftBytes_ :
                    std::string(source.bytes.begin(), source.bytes.end());
                request["sources"].push_back({{"filename", source.path}, {"contents", contents}});
            }
            for (const auto& include : includedSources_)
                request["frozen_includes"].push_back({{"filename", include.first}, {"contents", include.second}});
            const fs::path requestPath = dir / "request.json";
            std::ofstream out(requestPath, std::ios::binary);
            try { out << request.dump(); }
            catch (const std::exception&) { SetStatusText("Buffer is not valid UTF-8"); return; }
            out.close();
            if (!out) { SetStatusText("Cannot write build request"); return; }
            command = QuoteArg(wxString(engine.wstring())) + " --project-json " +
                      QuoteArg(wxString(requestPath.wstring())) + " " + QuoteArg(wxString(pendingResult_.wstring()));
        } else {
            command = QuoteArg(wxStandardPaths::Get().GetExecutablePath()) + " --build-worker " +
                      QuoteArg(path) + " " + QuoteArg(wxString(pendingResult_.wstring()));
            for (const auto& extra : extraSources_) command += " --source " + QuoteArg(extra);
            for (const auto& include : projectIncludes_) command += " --include " + QuoteArg(wxString::FromUTF8(include));
            for (const auto& define : projectDefines_) command += " --define " + QuoteArg(wxString::FromUTF8(define));
            if (!projectTop_.empty()) command += " --top " + QuoteArg(wxString::FromUTF8(projectTop_));
        }
        auto process = std::make_unique<wxProcess>(this, idBuildProcess);
        const long pid = wxExecute(command, wxEXEC_ASYNC | wxEXEC_HIDE_CONSOLE, process.get());
        if (pid == 0) { SetStatusText("Cannot start RTL build"); return; }
        buildJobs_[pid] = std::move(process);
        activeBuild_ = pid;
        buildStarted_ = std::chrono::steady_clock::now();
        buildTimer_.Start(100);
        SetStatusText("Building RTL... Esc cancels");
    }

private:
    bool RollbackPendingEdit() {
        pendingHistory_.reset();
        historyDirection_ = 0;
        if (pendingEditBackup_.empty()) return true;
        if (!currentTxn_.id.empty()) {
            currentTxn_.state = "rolledback";
            sf_txn::Write(currentTxn_, sf_txn::DefaultDir(), nullptr, nullptr);
            sf_txn::Remove(currentTxnFile_);
        }
        const fs::path target = fs::u8path(pendingEditPath_.ToStdString());
        std::ifstream saved(pendingEditBackup_, std::ios::binary);
        const std::string previous((std::istreambuf_iterator<char>(saved)), std::istreambuf_iterator<char>());
        auto unchanged = [&] {
            std::string err;
            const auto current = sigflow::sync::Snapshot::Load(target.string(), &err);
            return err.empty() && current.sha256 == pendingEditHash_;
        };
        fs::path recoveryBackup;
        std::string error;
        const bool ok = saved && unchanged() && AtomicReplace(target, previous, unchanged, &recoveryBackup, &error);
        if (!ok) {
            SetStatusText("Rebuild failed; source changed or rollback failed. Backup: " +
                          wxString(pendingEditBackup_.wstring()));
        } else {
            SetStatusText("Rebuild failed or cancelled; original source restored");
        }
        pendingEditBackup_.clear();
        pendingEditHash_.clear();
        pendingEditPath_.clear();
        return ok;
    }
    void RecoverTransactions() {
        std::vector<std::string> log;
        std::string error;
        sf_txn::Recover(sf_txn::DefaultDir(), &log, &error);
        if (!log.empty()) {
            wxString message;
            for (const auto& line : log) message += wxString::FromUTF8(line) + "\n";
            SetStatusText("Recovered unfinished edit transaction(s)");
            if (!selfTest_)
                wxMessageBox(message, "Transaction recovery", wxOK | wxICON_INFORMATION, this);
        }
    }

    bool CancelBuild() {
        if (activeBuild_ != 0) {
            wxKill(activeBuild_, wxSIGKILL, nullptr, wxKILL_CHILDREN);
            activeBuild_ = 0;
            buildTimer_.Stop();
            if (pendingEditBackup_.empty()) SetStatusText("RTL build cancelled");
            else return RollbackPendingEdit();
        }
        return true;
    }
    void OnBuildTimer(wxTimerEvent&) {
        if (activeBuild_ && std::chrono::steady_clock::now() - buildStarted_ > std::chrono::milliseconds(buildTimeoutMs_)) {
            const bool hadEdit = !pendingEditBackup_.empty();
            if (CancelBuild())
                SetStatusText(wxString::Format("RTL build timed out after %ld ms%s", buildTimeoutMs_,
                                               wxString::FromUTF8(hadEdit ? "; original source restored" : "")));
        }
    }
    void OnBuildFinished(wxProcessEvent& event) {
        if (seirTest_) {
            std::ofstream trace((seirTestReport_ + ".trace").ToStdString(), std::ios::app);
            trace << "build-finished pid=" << event.GetPid() << " active=" << activeBuild_ << "\n";
        }
        if (selfTest_) { std::ofstream trace((selfTestDirectory_ + "/trace.log").ToStdString(), std::ios::app); trace << "event " << selfTestPhase_ << "\n"; }
        const long pid = event.GetPid();
        auto it = buildJobs_.find(pid);
        if (it != buildJobs_.end()) {
            // Keep the handler alive until the Frame is destroyed: a nested
            // message loop may run CallAfter before OnTerminate has returned.
            completedJobs_.push_back(std::move(it->second));
            buildJobs_.erase(it);
        }
        if (pid != activeBuild_) return;
        activeBuild_ = 0;
        buildTimer_.Stop();
        sigflow::sync::SourceSet current;
        for (const auto& source : pendingPaths_) {
            std::string err;
            auto snap = sigflow::sync::Snapshot::Load(source.ToStdString(wxConvUTF8), &err);
            if (!err.empty()) {
                if (RollbackPendingEdit()) SetStatusText("Source changed during build; rebuild");
                return;
            }
            current.Add(std::move(snap));
        }
        if (sigflow::sync::SignatureOf(current) != pendingSignature_) {
            if (RollbackPendingEdit()) SetStatusText("Source changed during build; rebuild");
            return;
        }
        // An editor change can arrive while the worker is running. Never
        // publish its older result or show an error for an obsolete draft.
        if (pendingDraft_ && (draftPath_.empty() || pendingDraftBytes_ != draftBytes_)) {
            if (!draftPath_.empty()) editTimer_.StartOnce(1);
            return;
        }
        std::ifstream in(pendingResult_, std::ios::binary);
        json result = json::parse(in, nullptr, false);
        if (event.GetExitCode() != 0 || !result.is_object() || !result.value("ok", false)) {
            const auto detail = result.is_object() ? result.value("diagnostics", std::string()) : std::string();
            if (!selfTest_ && !pendingDraft_)
                wxMessageBox("RTL engine failed:\n\n" + wxString::FromUTF8(detail),
                             "Synthesis error", wxOK | wxICON_ERROR, this);
            if (pendingEditBackup_.empty())
                SetStatusText((pendingDraft_ ? "Draft has errors; edit to retry. Details: " : "RTL build failed; details: ") +
                              wxString(pendingResult_.wstring()));
            else RollbackPendingEdit();
            return;
        }
        try {
            const std::string text = result.at("netlist").get<std::string>();
            auto parsed = std::make_shared<json>(json::parse(text));
            std::vector<std::pair<std::string, std::string>> includesRead;
            for (const auto& item : result.at("includes"))
                includesRead.emplace_back(item.at(pendingDraft_ ? "filename" : "path").get<std::string>(), item.at("contents").get<std::string>());
            lastPath_ = pendingPath_;
            includedSources_ = std::move(includesRead);
            builtDraft_ = pendingDraft_;
            builtDraftBytes_ = pendingDraftBytes_;
            if (builtDraft_) book_->ChangeSelection(0);
            hasSourceMap_ = false;
            staleReported_ = false;
            sourceBytes_.clear();
            sourceSignature_.clear();
            if (!builtDraft_) {
                currentFile_.clear();
                sourceCtrl_->ChangeValue("");
            }
            netlistText_ = text;
            netlist_ = std::move(parsed);
            path_.clear();          // back to the top module
            ShowModule(projectTop_);
            BuildSourceMap();
            if (!hasSourceMap_ && !pendingEditBackup_.empty()) {
                RollbackPendingEdit();
                return;
            }
            if (!currentTxn_.id.empty()) {
                currentTxn_.state = "committed";
                sf_txn::Write(currentTxn_, sf_txn::DefaultDir(), nullptr, nullptr);
                sf_txn::Remove(currentTxnFile_);
            }
            FinalizeHistory();
            if (!pendingEditBackup_.empty()) {
                const std::string archiveId = currentTxn_.id.empty()
                    ? "manual-" + std::to_string(
                          std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch()).count())
                    : currentTxn_.id;
                std::error_code ignored;
                if (!sf_txn::ArchiveBackup(pendingEditBackup_, archiveId))
                    fs::remove(pendingEditBackup_, ignored);
            }
            pendingEditBackup_.clear();
            pendingEditHash_.clear();
            pendingEditPath_.clear();
        } catch (const std::exception& e) {
            RollbackPendingEdit();
            wxMessageBox(wxString::Format("netlist parse failed: %s", wxString::FromUTF8(e.what())),
                         "Parse error", wxOK | wxICON_ERROR, this);
        }
    }
    /// Lazily synthesize + parse the state machine (the FSM tab needs a second
    /// yosys run with `fsm_detect; fsm_extract; fsm_export`).
    void BuildFsmView() {
        if (lastPath_.empty() || fsmCanvas_->HasModel()) return;
        wxBusyCursor busy;
        SetStatusText("Synthesizing state machine view...");
        std::string log;
        std::string kiss2;   // 由 SynthesizeToJson 放进本次独立临时目录
        std::vector<std::string> extras;
        for (const auto& extra : extraSources_) extras.push_back(extra.ToStdString(wxConvUTF8));
        const std::string text = SynthesizeToJson(lastPath_.ToStdString(wxConvUTF8), projectTop_, &log, true, false,
                                                  &kiss2, extras, projectIncludes_, projectDefines_);
        if (text.empty()) {
            SetStatusText("state machine synthesis failed");
            return;
        }
        try {
            FsmModel model = ParseFsm(json::parse(text), lastPath_.ToStdString(wxConvUTF8), kiss2);
            if (!model.valid) {
                SetStatusText("no state machine found in this design");
                return;
            }
            const size_t states = model.states.size();
            const size_t trans = model.trans.size();
            const std::string module = model.module;
            fsmCanvas_->SetModel(std::move(model));
            SetStatusText(wxString::Format("FSM %s: %d states, %d transitions",
                                           wxString::FromUTF8(module),
                                           static_cast<int>(states), static_cast<int>(trans)));
        } catch (const std::exception& e) {
            SetStatusText(wxString::Format("state machine parse failed: %s", wxString::FromUTF8(e.what())));
        }
    }

    /// Technology Map page: device primitives via synth_gowin (also lazy).
    void BuildTechmapView() {
        if (lastPath_.empty() || techmapLoaded_) return;
        wxBusyCursor busy;
        SetStatusText("Synthesizing technology map (synth_gowin)...");
        std::string log;
        std::vector<std::string> extras;
        for (const auto& extra : extraSources_) extras.push_back(extra.ToStdString(wxConvUTF8));
        const std::string text =
            SynthesizeToJson(lastPath_.ToStdString(wxConvUTF8), projectTop_, &log, false, true, nullptr, extras,
                             projectIncludes_, projectDefines_);
        if (text.empty()) {
            SetStatusText("technology map synthesis failed");
            return;
        }
        try {
            auto design = std::make_shared<Design>(BuildDesign(json::parse(text), "", true));
            RankDesign(*design);
            OrderColumns(*design);
            MeasureAndPlace(*design);
            RouteDesign(*design);
            const size_t nodes = design->nodes.size();
            const size_t wires = design->edges.size();
            techmapCanvas_->SetDesign(design);
            techmapLoaded_ = true;
            SetStatusText(wxString::Format("technology map: %d primitives, %d wires",
                          static_cast<int>(nodes), static_cast<int>(wires)));
        } catch (const std::exception& e) {
            SetStatusText(wxString::Format("technology map parse failed: %s", wxString::FromUTF8(e.what())));
        }
    }

    void OnPageChanged(wxBookCtrlEvent& event) {
        if (builtDraft_ && event.GetSelection() != 0) {
            book_->ChangeSelection(0);
            SetStatusText("FSM and technology views require a saved source file");
            return;
        }
        if (event.GetSelection() == 1) BuildFsmView();
        else if (event.GetSelection() == 2) BuildTechmapView();
        event.Skip();
    }

    /// Build + show one module; empty name = auto-detected top module.
    void ShowModule(const std::string& moduleName) {
        if (!netlist_) return;
        auto design = std::make_shared<Design>(BuildDesign(*netlist_, moduleName));
        RankDesign(*design);
        OrderColumns(*design);
        MeasureAndPlace(*design);
        RouteDesign(*design);
        BuildTree(*design);
        canvas_->SetDesign(design);
        wxString crumb = wxFileName(lastPath_).GetFullName();
        for (const auto& level : path_) crumb += " > " + wxString::FromUTF8(level);
        SetTitle(wxString::Format("RTL Viewer - %s [%s]", crumb, wxString::FromUTF8(design->name)));
        SetStatusText(wxString::Format("%s  -  %d nodes, %d wires, %d columns",
                                       crumb, static_cast<int>(design->nodes.size()),
                                       static_cast<int>(design->edges.size()),
                                       design->columns));
    }

    void EnterEditableCluster(const std::string& cellType) {
        if (!sgView_ || !book_) return;
        for (size_t i = 0; i < book_->GetPageCount(); ++i) {
            if (book_->GetPage(i) == sgView_) {
                book_->SetSelection(i);
                SingleGraphOpenClusterForCellType(sgView_, cellType);
                return;
            }
        }
    }

    /// Double-click on a hierarchy box: enter that submodule in the editable view if present.
    void EnterModule(const std::string& type) {
        if (sgView_ && book_) {
            for (size_t i = 0; i < book_->GetPageCount(); ++i) {
                if (book_->GetPage(i) == sgView_) {
                    book_->SetSelection(i);
                    SingleGraphOpenModule(sgView_, type);
                    return;
                }
            }
        }
        if (!netlist_) return;
        const json& modules = netlist_->at("modules");
        if (!modules.contains(type)) {
            SetStatusText(wxString::Format("module %s not in netlist", wxString::FromUTF8(type)));
            return;
        }
        path_.push_back(type);
        ShowModule(type);
    }

    void GoUpLevel() {
        if (path_.empty()) return;
        path_.pop_back();
        ShowModule(path_.empty() ? std::string() : path_.back());
    }

    void BuildTree(const Design& design) {
        syncing_ = true;
        tree_->Freeze();
        tree_->DeleteAllItems();
        items_.clear();
        const wxTreeItemId root = tree_->AddRoot("root");
        struct Row { const char* label; Kind kind; };
        const Row rows[] = {
            {"Input ports", Kind::InPort}, {"Output ports", Kind::OutPort},
            {"Instances", Kind::Hier},     {"Registers", Kind::Reg},
            {"Combinational", Kind::Comb},
        };
        for (const auto& row : rows) {
            const wxTreeItemId group = tree_->AppendItem(root, wxString::FromUTF8(row.label));
            for (size_t i = 0; i < design.nodes.size(); ++i) {
                if (design.nodes[i].kind != row.kind) continue;
                const wxTreeItemId item = tree_->AppendItem(group, wxString::FromUTF8(design.nodes[i].name));
                tree_->SetItemData(item, new NodeItemData(static_cast<int>(i)));
                items_[static_cast<int>(i)] = item;
            }
            tree_->Expand(group);
        }
        tree_->Thaw();
        syncing_ = false;
    }

    void SyncTreeToSelection(int index) {
        if (index < 0 || !tree_->GetCount()) return;
        const auto it = items_.find(index);
        if (it == items_.end()) return;
        syncing_ = true;
        tree_->SelectItem(it->second);
        tree_->EnsureVisible(it->second);
        syncing_ = false;
        const Design* d = canvas_->DesignPtr();
        if (d && index < static_cast<int>(d->nodes.size())) {
            const Node& n = d->nodes[static_cast<size_t>(index)];
            wxString where;
            if (!n.src.empty()) where = "  at " + wxString::FromUTF8(n.src);
            SetStatusText(wxString::Format("%s  [%s]  width %d  fanin %d  fanout %d%s",
                                           wxString::FromUTF8(n.name), wxString::FromUTF8(n.type),
                                           n.width, static_cast<int>(n.ins.size()), static_cast<int>(n.outs.size()),
                                           where));
        }
    }

    // ---------------------------------------------------------- source panel (P2)
    void SetSourceInfo(const wxString& text) {
        if (sourceInfo_) sourceInfo_->SetLabel(text);
    }

    /// 用当前网表 + 源文件集合建一次映射（多文件：自动收集 netlist 里出现过的 src）。
    void BuildSourceMap() {
        hasSourceMap_ = false;
        sourceMap_ = sigflow::sync::SourceMap();
        if (lastPath_.empty() || netlistText_.empty()) {
            SetSourceInfo("No source map");
            return;
        }
        std::vector<std::string> extras;
        extras.reserve(extraSources_.size());
        for (const auto& extra : extraSources_) extras.push_back(extra.ToStdString(wxConvUTF8));
        for (const auto& include : includedSources_) extras.push_back(include.first);
        sigflow::sync::SourceSet set = CollectSources(*netlist_, lastPath_.ToStdString(wxConvUTF8), extras);
        if (set.empty()) {
            SetSourceInfo("No source file could be loaded");
            return;
        }
        for (const auto& include : includedSources_) {
            const auto* snapshot = set.Find(include.first);
            if (!snapshot) { SetSourceInfo("Include missing; rebuild graph"); return; }
            std::string text(snapshot->bytes.begin(), snapshot->bytes.end());
#ifdef _WIN32
            std::string translated;
            for (size_t i = 0; i < text.size(); ++i) {
                if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
                if (text[i] == '\x1a') break;
                translated.push_back(text[i]);
            }
            text = std::move(translated);
#endif
            if (text != include.second) { SetSourceInfo("Include changed; rebuild graph"); return; }
        }
        diskSourceSignature_ = sigflow::sync::SignatureOf(set);
        if (builtDraft_) {
            sigflow::sync::SourceSet draftSet;
            for (const auto& file : set.files()) {
                if (sigflow::sync::SamePath(file.path, lastPath_.ToStdString())) {
                    const std::vector<uint8_t> bytes(builtDraftBytes_.begin(), builtDraftBytes_.end());
                    draftSet.Add(sigflow::sync::Snapshot::FromBytes(file.path, bytes));
                } else draftSet.Add(file);
            }
            set = std::move(draftSet);
        }
        std::string err;
        sigflow::sync::BuildOptions opt;
        opt.stage = "rtl";
        opt.producer = netlist_->value("creator", std::string());
        opt.passes = "hierarchy,proc,opt";
        sourceMap_ = sigflow::sync::SourceMap::Build(netlistText_, set, opt, &err);
        if (!err.empty()) {
            SetSourceInfo(wxString::FromUTF8("source map: " + err));
            return;
        }
        hasSourceMap_ = true;
        sourceSignature_ = sigflow::sync::SignatureOf(set);
        const sigflow::sync::Stats& s = sourceMap_.stats();
        wxString info = wxString::Format(
            "%d file(s)  -  %d spans  -  %d block-level  -  %d ambiguous  -  %s",
            static_cast<int>(set.files().size()), s.entries, s.coarse, s.ambiguous,
            wxString::FromUTF8(sourceMap_.mapping_id().substr(0, 8)));
        if (sourceMap_.bits_auto_skipped()) info += "  ·  bits auto-skipped";
        if (builtDraft_) info += "  ·  UNSAVED BUFFER";
        SetSourceInfo(info);
        ShowSourceFile(sourceMap_.snapshot().norm);
    }

    /// 在面板里显示某个源文件（多文件时随选择切换）。
    void ShowSourceFile(const std::string& norm) {
        if (!sourceCtrl_) return;
        for (const auto& file : sourceMap_.sources().files()) {
            if (!norm.empty() && file.norm != norm) continue;
            const bool preserveEditor = !draftPath_.empty() &&
                sigflow::sync::SamePath(file.norm, draftPath_) &&
                sigflow::sync::SamePath(file.norm, currentFile_);
            currentFile_ = file.norm;
            if (!draftPath_.empty() && sigflow::sync::SamePath(file.norm, draftPath_))
                sourceBytes_ = draftBytes_;
            else
                sourceBytes_.assign(file.bytes.begin(), file.bytes.end());
            wxString text = wxString::FromUTF8(sourceBytes_.data(), sourceBytes_.size());
            if (text.empty())  // 非法 UTF-8：退回 8-bit，至少还能显示与定位
                text = wxString::From8BitData(sourceBytes_.data(), sourceBytes_.size());
            if (preserveEditor && sourceCtrl_->GetValue() == text) return;
            sourceCtrl_->ChangeValue(text);
            sourceCtrl_->SetModified(false);
            sourceCtrl_->SetInsertionPoint(0);
            return;
        }
        sourceCtrl_->ChangeValue("");
    }

    /// 图 → 码：选中节点 → 高亮源区间（多候选时显示 1/N，不静默丢掉其余）。
    void SyncSourceToSelection(int index) {
        if (!hasSourceMap_ || sourceDriven_) return;
        const Design* d = canvas_->DesignPtr();
        if (d == nullptr || index < 0 || index >= static_cast<int>(d->nodes.size())) return;
        const Node& node = d->nodes[static_cast<size_t>(index)];
        if (node.subject.empty()) return;
        const auto spans = sourceMap_.SpansOf(node.subject);
        if (spans.empty()) {
            std::string why = "no span (synthesised away or external)";
            for (const auto& d : sourceMap_.diagnostics()) {
                if (d.subject != node.subject) continue;
                if (d.reason == "generated")
                    why = "generated by " + (d.detail.empty() ? std::string("a pass") : d.detail) +
                          " — no source location";
                else if (d.reason == "no_src")
                    why = "no src attribute in the netlist";
                break;
            }
            SetSourceInfo(wxString::Format("%s  -  %s", wxString::FromUTF8(node.name),
                                           wxString::FromUTF8(why)));
            return;
        }
        if (spanNode_ != index) { spanNode_ = index; spanCursor_ = 0; }
        const size_t spanIndex = spanCursor_ % spans.size();
        const sigflow::sync::Entry* entry = spans[spanIndex];
        if (entry->file != currentFile_) ShowSourceFile(entry->file);
        const size_t cs = Utf8ByteToChar(sourceBytes_, entry->span.start);
        const size_t ce = Utf8ByteToChar(sourceBytes_, entry->span.end);
        sourceCtrl_->SetSelection(static_cast<long>(cs), static_cast<long>(ce));
        sourceCtrl_->ShowPosition(static_cast<long>(cs));
        highlightTimer_.StartOnce(1600);
        wxString extra;
        if (spans.size() > 1)
            extra += wxString::Format("  -  candidate %d/%d (Ctrl+])",
                                      static_cast<int>(spanIndex + 1),
                                      static_cast<int>(spans.size()));
        if (entry->coarse) extra += "  ·  block-level";
        if (!entry->file.empty())
            extra += "  ·  " +
                     wxFileName(wxString::FromUTF8(entry->file)).GetFullName();
        SetSourceInfo(wxString::Format("%s  -  %s  -  %s%s",
                                       wxString::FromUTF8(node.name),
                                       wxString::FromUTF8(sigflow::sync::ToString(entry->kind)),
                                       wxString::FromUTF8(entry->provenance), extra));
    }

    /// 边（单个 bit）→ 位级驱动者；顺带高亮第一个驱动者的源码。
    void SyncEdgeInfo(int index) {
        const Design* d = canvas_->DesignPtr();
        if (d == nullptr || index < 0 || index >= static_cast<int>(d->edges.size())) return;
        const Edge& edge = d->edges[static_cast<size_t>(index)];
        wxString info = wxString::Format("net %s  width %d", wxString::FromUTF8(edge.net),
                                         edge.width);
        if (!hasSourceMap_ || edge.bitkey.empty()) {
            SetStatusText(info);
            return;
        }
        auto found = sourceMap_.bits().find(edge.bitkey);
        if (found == sourceMap_.bits().end()) {
            SetStatusText(info + "  ·  bit not indexed (map built with --no-bits?)");
            return;
        }
        const sigflow::sync::BitInfo& bit = found->second;
        if (bit.owners.empty()) {
            SetStatusText(info + wxString::Format("  -  %s (no driver in JSON)",
                                                  wxString::FromUTF8(bit.kind)));
            return;
        }
        wxString who;
        for (size_t i = 0; i < bit.owners.size(); ++i) {
            if (i) who += ", ";
            who += wxString::FromUTF8(bit.owners[i].subject.name + "." + bit.owners[i].pin);
        }
        SetStatusText(info + wxString::Format("  -  %d driver(s): ", static_cast<int>(bit.owners.size())) + who);
        for (size_t i = 0; i < d->nodes.size(); ++i) {
            if (d->nodes[i].subject == bit.owners.front().subject.key()) {
                SyncSourceToSelection(static_cast<int>(i));
                break;
            }
        }
    }

    // ------------------------------------------------------- S2 rewire (P5)
    bool DiskSnapshotCurrent() const {
        if (!hasSourceMap_ || sourceMap_.sources().empty()) return false;
        sigflow::sync::SourceSet fresh;
        for (const auto& file : sourceMap_.sources().files()) {
            std::string error;
            auto snapshot = sigflow::sync::Snapshot::Load(file.path, &error);
            if (!error.empty()) return false;
            fresh.Add(std::move(snapshot));
        }
        return sigflow::sync::SignatureOf(fresh) == diskSourceSignature_;
    }
    bool SourceSnapshotCurrent() const {
        if (builtDraft_ || (!draftPath_.empty() &&
            sigflow::sync::SamePath(draftPath_, lastPath_.ToStdString()))) return false;
        return DiskSnapshotCurrent();
    }

    /// 节点 → 源码表达式文本（取 span 切片）。
    std::string TextOfNode(const Node& node) {
        if (!hasSourceMap_ || node.subject.empty()) return "";
        const auto spans = sourceMap_.SpansOf(node.subject);
        if (spans.size() != 1 || spans.front()->coarse ||
            spans.front()->kind != sigflow::sync::EntryKind::Expression) return "";
        const sigflow::sync::Entry* entry = spans.front();
        for (const auto& file : sourceMap_.sources().files()) {
            if (file.norm != entry->file) continue;
            if (entry->span.end > file.bytes.size()) return "";
            return std::string(
                reinterpret_cast<const char*>(file.bytes.data() + entry->span.start),
                entry->span.end - entry->span.start);
        }
        return "";
    }

    /// 拖一根线到输出端口：把驱动节点的源码表达式接到该输出上。
    void RewireToPort(int edgeIndex, int nodeIndex) {
        if (!SourceSnapshotCurrent()) {
            SetStatusText("rewire: source changed; rebuild first");
            return;
        }
        const Design* d = canvas_->DesignPtr();
        if (!d || edgeIndex < 0 || edgeIndex >= static_cast<int>(d->edges.size())) return;
        if (nodeIndex < 0 || nodeIndex >= static_cast<int>(d->nodes.size())) return;
        const Node& target = d->nodes[nodeIndex];
        if (target.kind != Kind::OutPort) {
            SetStatusText("rewire: drop the wire on an output port");
            return;
        }
        const Edge& edge = d->edges[edgeIndex];
        if (edge.src < 0 || edge.src >= static_cast<int>(d->nodes.size()) ||
            edge.bitkey.empty()) {
            SetStatusText("rewire: unsupported edge or bit range");
            return;
        }
        const Node& driver = d->nodes[edge.src];
        const auto owners = sourceMap_.OwnersOf(edge.bitkey);
        if (driver.outs.size() != 1 || owners.size() != 1 ||
            owners.front()->subject.key() != driver.subject) {
            SetStatusText("rewire: ambiguous driver or unsupported width");
            return;
        }
        std::string expr;
        if (driver.kind == Kind::InPort && driver.width == target.width &&
            !driver.name.empty() &&
            (std::isalpha(static_cast<unsigned char>(driver.name[0])) || driver.name[0] == '_') &&
            std::all_of(driver.name.begin() + 1, driver.name.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '_' || c == '$';
            })) {
            // The drawing contains one edge per bit. A bus drag means the entire
            // input port only when every bit has the same unambiguous owner.
            std::set<std::string> bits;
            for (const auto& candidate : d->edges) {
                if (candidate.src != edge.src || candidate.bitkey.empty()) continue;
                const auto bitOwners = sourceMap_.OwnersOf(candidate.bitkey);
                if (bitOwners.size() != 1 || bitOwners.front()->subject.key() != driver.subject) {
                    SetStatusText("rewire: ambiguous input bus driver");
                    return;
                }
                bits.insert(candidate.bitkey);
            }
            if (bits.size() == static_cast<size_t>(driver.width)) expr = driver.name;
        } else if (edge.width == 1 && driver.width == 1 && target.width == 1) {
            expr = TextOfNode(driver);
        }
        if (expr.empty()) {
            SetStatusText("rewire: driver has no source expression");
            return;
        }
        const wxString intentArgs =
            "--intent rewire --signal " + QuoteArg(wxString::FromUTF8(target.name)) +
            " --new-expr " + QuoteArg(wxString::FromUTF8(expr)) +
            " --sink " + QuoteArg("port:" + wxString::FromUTF8(target.name));
        const wxString liftArgs =
            "--intent rewire --signal " + QuoteArg(wxString::FromUTF8(target.name));
        RunIntent(intentArgs, liftArgs, "rewire candidates");
    }


    /// 跑一次 patch：先列 site（多候选由用户选择），再展示全部候选并应用。
    void RunIntent(const wxString& intentArgs, const wxString& liftArgs,
                   const wxString& title) {
        if (!SourceSnapshotCurrent()) {
            SetStatusText("Source changed on disk; rebuild before editing");
            return;
        }
        const Design* d = canvas_->DesignPtr();
        if (!d) return;
        static int runCounter = 0;
        wxFileName tmp(wxFileName::GetTempDir(), "");
        tmp.AppendDir(wxString::Format("rtlviewer-intent-%lu-%d", wxGetProcessId(),
                                       ++runCounter));
        PatchContext context;
        std::string error;
        if (!PreparePatchContext(netlistText_, lastPath_, wxString::FromUTF8(d->full_name),
                                 tmp.GetPath(), &context, &error)) {
            wxMessageBox(wxString::FromUTF8(error), title, wxOK | wxICON_WARNING, this);
            return;
        }

        wxString patchArgs = intentArgs;
        json sites;
        std::string liftError;
        if (ListPatchSites(context, lastPath_, wxString::FromUTF8(d->full_name),
                          liftArgs, &sites, &liftError)) {
            const auto& list = sites.value("sites", json::array());
            if (list.size() > 1) {
                wxArrayString choices;
                for (size_t i = 0; i < list.size(); ++i) {
                    const auto& site = list[i];
                    choices.Add(wxString::Format(
                        "[%d] %s %s %s  %s", static_cast<int>(i),
                        wxString::FromUTF8(site.value("module", std::string())),
                        wxString::FromUTF8(site.value("kind", std::string())),
                        wxString::FromUTF8(site.value("text", std::string())),
                        site.value("lvalue", false)
                            ? "lvalue " + wxString::FromUTF8(site.value("lvalue", std::string()))
                            : wxString()));
                }
                wxSingleChoiceDialog picker(this, "Multiple sites match this intent",
                                            title, choices);
                if (picker.ShowModal() != wxID_OK) return;
                patchArgs += wxString::Format(" --site %d", picker.GetSelection());
            }
        }

        std::ifstream sourceStream(fs::u8path(lastPath_.ToStdString()), std::ios::binary);
        const std::string sourceBytes((std::istreambuf_iterator<char>(sourceStream)),
                                      std::istreambuf_iterator<char>());
        StartPatchAsync(context, patchArgs, title, sourceBytes);
    }

    /// Keep the previous SEIR graph visible, but never present it as current.
    void MarkSeirStale(const wxString& reason) {
        if (!seirCanvas_ || !seirCanvas_->DesignPtr()) return;
        seirStale_ = true;
        const int page = book_->FindPage(seirCanvas_);
        if (page != wxNOT_FOUND) book_->SetPageText(page, "SEIR (stale)");
        SetStatusText("SEIR projection stale: " + reason);
    }

    /// Re-hash the projected source; an external edit must never be silently
    /// located through the old projection.
    bool CheckSeirSourceFreshness() {
        if (seirStale_ || seirSourcePath_.empty()) return false;
        std::string error;
        const auto snapshot = sigflow::sync::Snapshot::Load(seirSourcePath_, &error);
        if (!error.empty() || snapshot.sha256 != seirSourceSha_) {
            MarkSeirStale("source changed on disk; reload projection");
            return true;
        }
        return false;
    }

    /// Phase-3 GUI candidate: apply a checked SEIR operator plan, then reload/undo.
    /// SEIR: drop a wire on an input port = rewire the read that wire carries.
    ///
    /// The canvas already owns the press/drag/release gesture (shared with the
    /// RTL page); this only turns a completed drop into a checked plan.
    void OnSeirEdgeDrop(int edge, int target) {
        if (!seirCanvas_ || !seirCanvas_->DesignPtr()) return;
        if (seirStale_ || CheckSeirSourceFreshness()) {
            SetStatusText("Reload a fresh SEIR projection before editing");
            return;
        }
        const Design& design = *seirCanvas_->DesignPtr();
        if (edge < 0 || edge >= static_cast<int>(design.edges.size())) {
            SetStatusText(wxString::Format("SEIR drag: edge %d out of range (edges=%d)",
                                           edge, static_cast<int>(design.edges.size())));
            return;
        }
        const Edge& dragged = design.edges[static_cast<size_t>(edge)];
        if (dragged.src < 0 ||
            design.nodes[static_cast<size_t>(dragged.src)].kind != Kind::InPort) {
            SetStatusText("SEIR: drag a wire that starts at an input port");
            return;
        }
        // The wire is derived from the operator, not from the read, so the CLI
        // resolves the read by signal name and refuses an ambiguous one.
        const Node& sourceNode = design.nodes[static_cast<size_t>(dragged.src)];
        if (target < 0 || target >= static_cast<int>(design.nodes.size())) {
            SetStatusText(wxString::Format("SEIR drag: target %d out of range (%d nodes)",
                                           target, static_cast<int>(design.nodes.size())));
            return;
        }
        const Node& node = design.nodes[static_cast<size_t>(target)];
        if (node.kind != Kind::InPort) {
            SetStatusText("SEIR: drop the wire on an input port");
            return;
        }
        const std::string oldSignal = design.nodes[static_cast<size_t>(dragged.src)].name;
        if (oldSignal == node.name) {
            SetStatusText("SEIR: wire already reads " + wxString::FromUTF8(node.name));
            return;
        }
        static int counter = 0;
        const wxString planPath = wxFileName::GetTempDir() + wxFILE_SEP_PATH +
            wxString::Format("seir-rewire-%d-%d.json",
                             static_cast<int>(wxGetProcessId()), ++counter);
        const wxString script = RepoRoot() +
            "/Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/seir_edit_cli.py";
        const wxString cmd = "python -X utf8 " + QuoteArg(script) +
            " --source " + QuoteArg(lastPath_) + " --top " +
            QuoteArg(wxString::FromUTF8(design.name)) +
            " --kind rewire --target-signal " + QuoteArg(wxString::FromUTF8(sourceNode.name)) +
            " --new-signal " + QuoteArg(wxString::FromUTF8(node.name)) +
            " --out " + QuoteArg(planPath) + " --cache-dir " + QuoteArg(SeirCacheDir());
        wxArrayString output;
        const int code = wxExecute(cmd, output, wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE);
        std::ifstream in(fs::u8path(planPath.ToStdString()), std::ios::binary);
        json planDoc = json::parse(in, nullptr, false);
        in.close();
        if (code != 0 || planDoc.is_discarded() || !planDoc.value("ok", false)) {
            wxString message;
            for (size_t i = 0; i < output.GetCount(); ++i) message += output[i] + "\n";
            if (seirTest_) {
                SetStatusText("SEIR drag: plan failed code=" + wxString::Format("%d", code) +
                              " err=" + wxString::FromUTF8(planDoc.value("error", std::string())) +
                              " out=" + message.Left(200));
                return;
            }
            wxMessageBox("SEIR rewire rejected:\n" + message +
                         wxString::FromUTF8(planDoc.value("error", std::string())),
                         "SEIR rewire", wxOK | wxICON_WARNING, this);
            return;
        }
        const auto& plan = planDoc["plan"];
        const auto& reference = planDoc["reference"];
        json candidateEdits = json::array();
        for (const auto& edit : plan.value("edits", json::array())) {
            candidateEdits.push_back({{"start", edit.value("start", 0)},
                                      {"end", edit.value("end", 0)},
                                      {"replacement", edit.value("new", std::string())}});
        }
        const bool exhaustive = reference.value("mode", std::string()) == "exhaustive" &&
                                plan.value("check_status", std::string()) == "checked_exhaustive";
        json candidate = {
            {"id", "seir-rewire"}, {"strategy", "seir-rewire"}, {"accepted", exhaustive},
            {"note", exhaustive ? "SEIR exhaustive local rewire"
                                : "sampled reference: apply disabled"},
            {"edits", candidateEdits},
            {"scope", json::object()}, {"remap", json::object()},
            {"validation", {
                {"checked", true}, {"intent_ok", true},
                {"frame_ok", reference.value("frame_preserved", false)},
                {"proof", {{"mode", reference.value("mode", std::string())},
                           {"status", plan.value("check_status", std::string())}}},
                {"reason", ""}}},
        };
        json doc = {{"candidates", json::array({candidate})},
                    {"target", {{"impact", {{"frame", reference.value("frame", json::array())},
                                            {"target_changed", reference.value("target_changed", 0)}}}}}};
        std::string sourceBytes;
        {
            std::ifstream sourceStream(fs::u8path(lastPath_.ToStdString()), std::ios::binary);
            sourceBytes.assign(std::istreambuf_iterator<char>(sourceStream),
                               std::istreambuf_iterator<char>());
        }
        if (!seirTest_) {
            CandidateDialog dialog(this, doc, "SEIR rewire candidate", sourceBytes);
            if (dialog.ShowModal() != wxID_OK) return;
        }
        wxString applyError;
        if (!ApplySeirPlanDoc(planDoc, &applyError)) {
            wxMessageBox("SEIR rewire failed: " + applyError, "SEIR rewire",
                         wxOK | wxICON_ERROR, this);
            return;
        }
        SetStatusText("SEIR: rewired " + wxString::FromUTF8(oldSignal) + " -> " +
                      wxString::FromUTF8(node.name));
    }

    void OnSeirReplaceOp(wxCommandEvent&) {
        if (!seirCanvas_ || !seirCanvas_->DesignPtr() || seirStale_ ||
            CheckSeirSourceFreshness()) {
            SetStatusText("Reload a fresh SEIR projection before editing");
            return;
        }
        const int index = seirCanvas_->Selected();
        const auto& nodes = seirCanvas_->DesignPtr()->nodes;
        if (index < 0 || index >= static_cast<int>(nodes.size())) {
            SetStatusText("Select a SEIR operator node first");
            return;
        }
        const Node& node = nodes[static_cast<size_t>(index)];
        const auto found = seirOrigins_.find(node.subject);
        if (found == seirOrigins_.end() || found->second.semantic.empty() ||
            node.type != "operator") {
            SetStatusText("Selected SEIR node is not an editable operator");
            return;
        }
        const wxString current = wxString::FromUTF8(node.name);
        wxArrayString operators;
        operators.Add("+"); operators.Add("-"); operators.Add("&");
        operators.Add("|"); operators.Add("^");
        wxSingleChoiceDialog picker(this, "Checked local operator replacement", "SEIR edit",
                                    operators);
        picker.SetSelection(operators.Index(current) == wxNOT_FOUND ? 0 :
                            operators.Index(current) == 0 ? 1 : 0);
        if (picker.ShowModal() != wxID_OK) return;
        const wxString newOp = picker.GetStringSelection();
        if (newOp == current) {
            SetStatusText("Operator is already selected");
            return;
        }
        static int counter = 0;
        wxFileName tmp(wxFileName::GetTempDir(), "");
        tmp.AppendDir(wxString::Format("rtlviewer-seir-edit-%lu-%d", wxGetProcessId(),
                                       ++counter));
        wxFileName::Mkdir(tmp.GetPath(), 0777, wxPATH_MKDIR_FULL);
        const wxString planPath = tmp.GetPath() + "/plan.json";
        const wxString script = RepoRoot() +
            "/Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/seir_edit_cli.py";
        const wxString cmd = "python -X utf8 " + QuoteArg(script) +
            " --source " + QuoteArg(lastPath_) + " --top " +
            QuoteArg(wxString::FromUTF8(seirCanvas_->DesignPtr()->name)) +
            " --target-expr " + QuoteArg(wxString::FromUTF8(found->second.semantic)) +
            " --new-op " + QuoteArg(newOp) + " --out " + QuoteArg(planPath) +
            " --cache-dir " + QuoteArg(SeirCacheDir());
        wxArrayString output;
        const int code = wxExecute(cmd, output, wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE);
        std::ifstream in(fs::u8path(planPath.ToStdString()), std::ios::binary);
        json planDoc = json::parse(in, nullptr, false);
        if (code != 0 || planDoc.is_discarded() || !planDoc.value("ok", false)) {
            wxString message;
            for (size_t i = 0; i < output.GetCount(); ++i) message += output[i] + "\n";
            wxMessageBox("SEIR edit rejected:\n" + message +
                         wxString::FromUTF8(planDoc.value("error", std::string())),
                         "SEIR edit", wxOK | wxICON_WARNING, this);
            return;
        }
        const auto& plan = planDoc["plan"];
        const auto& reference = planDoc["reference"];
        json candidateEdits = json::array();
        for (const auto& edit : plan.value("edits", json::array())) {
            candidateEdits.push_back({{"start", edit.value("start", 0)},
                                      {"end", edit.value("end", 0)},
                                      {"replacement", edit.value("new", std::string())}});
        }
        const bool exhaustive = reference.value("mode", std::string()) == "exhaustive" &&
                                plan.value("check_status", std::string()) == "checked_exhaustive";
        json candidate = {
            {"id", "seir-1"}, {"strategy", "seir-operator"}, {"accepted", exhaustive},
            {"note", exhaustive ? "SEIR exhaustive local operator replacement"
                                : "sampled reference: apply disabled"},
            {"edits", candidateEdits},
            {"scope", json::object()}, {"remap", json::object()},
            {"validation", {
                {"checked", true}, {"intent_ok", true},
                {"frame_ok", reference.value("frame_preserved", false)},
                {"proof", {{"mode", reference.value("mode", std::string())},
                           {"status", plan.value("check_status", std::string())}}},
                {"reason", ""}}},
        };
        json doc = {{"candidates", json::array({candidate})},
                    {"target", {{"impact", {{"frame", reference.value("frame", json::array())},
                                            {"target_changed", reference.value("target_changed", 0)}}}}}};
        std::string sourceBytes;
        {
            std::ifstream sourceStream(fs::u8path(lastPath_.ToStdString()), std::ios::binary);
            sourceBytes.assign(std::istreambuf_iterator<char>(sourceStream),
                               std::istreambuf_iterator<char>());
        }
        CandidateDialog dialog(this, doc, "SEIR operator candidate", sourceBytes);
        if (dialog.ShowModal() != wxID_OK) return;
        wxString applyError;
        if (!ApplySeirPlanDoc(planDoc, &applyError)) {
            wxMessageBox("SEIR apply failed: " + applyError, "SEIR edit",
                         wxOK | wxICON_ERROR, this);
        }
    }

    /// Apply a checked CLI plan through the existing backup/history path.
    bool ApplySeirPlanDoc(const json& planDoc, wxString* errorOut) {
        const auto& plan = planDoc["plan"];
        const auto& reference = planDoc["reference"];
        if (reference.value("mode", std::string()) != "exhaustive" ||
            plan.value("check_status", std::string()) != "checked_exhaustive") {
            if (errorOut) *errorOut = "sampled reference cannot be applied as a verified edit";
            return false;
        }
        std::string sourceBytes;
        {
            std::ifstream sourceStream(fs::u8path(lastPath_.ToStdString()), std::ios::binary);
            sourceBytes.assign(std::istreambuf_iterator<char>(sourceStream),
                               std::istreambuf_iterator<char>());
        }
        const std::string newSource = planDoc.value("new_source", std::string());
        if (newSource.empty() ||
            sigflow::sync::Sha256Hex(sourceBytes) != plan.value("old_sha256", std::string())) {
            if (errorOut) *errorOut = "source changed after SEIR plan";
            return false;
        }
        std::string journalError;
        currentTxn_ = sf_txn::Journal{};
        currentTxn_.id = "txn-seir-" + std::to_string(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count()) +
            "-" + std::to_string(wxGetProcessId());
        currentTxn_.state = "prepared";
        currentTxn_.candidate_sha256 = sigflow::sync::Sha256Hex(newSource);
        currentTxn_.baseline = diskSourceSignature_;
        std::error_code txnDirError;
        fs::create_directories(sf_txn::DefaultDir(), txnDirError);
        const fs::path preparedBackup = sf_txn::DefaultDir() / (currentTxn_.id + ".backup");
        if (txnDirError || !sf_txn::WriteFile(preparedBackup, sourceBytes)) {
            if (errorOut) *errorOut = "cannot persist transaction backup";
            return false;
        }
        currentTxn_.entries.push_back({lastPath_.ToStdString(), preparedBackup.string(),
                                       sigflow::sync::Sha256Hex(newSource)});
        if (!sf_txn::Write(currentTxn_, sf_txn::DefaultDir(), &currentTxnFile_, &journalError)) {
            if (errorOut) *errorOut = "cannot write transaction journal: " +
                                      wxString::FromUTF8(journalError);
            return false;
        }
        fs::path backup;
        std::string error;
        if (!AtomicReplace(fs::u8path(lastPath_.ToStdString()), newSource,
                           [this] { return SourceSnapshotCurrent(); }, &backup, &error)) {
            currentTxn_.state = "failed";
            sf_txn::Write(currentTxn_, sf_txn::DefaultDir(), nullptr, nullptr);
            sf_txn::Remove(currentTxnFile_);
            if (errorOut) *errorOut = wxString::FromUTF8(error);
            return false;
        }
        currentTxn_.state = "applied";
        sf_txn::Write(currentTxn_, sf_txn::DefaultDir(), nullptr, nullptr);
        pendingEditBackup_ = backup;
        pendingEditHash_ = sigflow::sync::Sha256Hex(newSource);
        pendingEditPath_ = lastPath_;
        MarkSeirStale("SEIR edit applied; rebuild/reload projection");
        Load(lastPath_);
        if (!activeBuild_) RollbackPendingEdit();
        return true;
    }

    /// Phase-2 read-only projection: run seir_view.py and show its nodes/edges.
    void OnSeirView(wxCommandEvent&) {
        seirProjecting_ = true;
        struct ProjectionGuard {
            bool& flag;
            ~ProjectionGuard() { flag = false; }
        } projectionGuard{seirProjecting_};
        if (lastPath_.empty()) {
            SetStatusText("Open a source file first");
            return;
        }
        if (!draftPath_.empty()) {
            SetStatusText("Save/discard the unsaved buffer before loading a SEIR projection");
            return;
        }
        const Design* current = canvas_->DesignPtr();
        if (!current) {
            SetStatusText("Build the netlist first");
            return;
        }
        wxString top = projectTop_.empty()
                           ? wxString::FromUTF8(current->name)
                           : wxString::FromUTF8(projectTop_);
        static int counter = 0;
        wxFileName tmp(wxFileName::GetTempDir(), "");
        tmp.AppendDir(wxString::Format("rtlviewer-seir-%lu-%d", wxGetProcessId(), ++counter));
        if (!wxFileName::Mkdir(tmp.GetPath(), 0777, wxPATH_MKDIR_FULL)) {
            SetStatusText("Cannot create SEIR projection directory");
            return;
        }
        const wxString viewPath = tmp.GetPath() + "/view.json";
        const wxString script = RepoRoot() + "/Lab_Bear2/RTL_Viewer_Bear2/tools/seir-core/seir_view.py";
        const wxString cmd = "python -X utf8 " + QuoteArg(script) + " --source " +
                             QuoteArg(lastPath_) + " --top " + QuoteArg(top) +
                             " --out " + QuoteArg(viewPath);
        wxArrayString output;
        const int code = wxExecute(cmd, output, wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE);
        wxString message;
        for (size_t i = 0; i < output.GetCount(); ++i) message += output[i] + "\n";
        if (code != 0) {
            MarkSeirStale("projection failed; previous graph retained");
            SetStatusText("SEIR projection unavailable for this source");
            wxMessageBox("SEIR projection is currently limited to the declared subset "
                         "(single module, fixed-width 2-state unsigned assign).\n\n" +
                         message.Right(1200), "SEIR (read-only)", wxOK | wxICON_WARNING, this);
            return;
        }
        std::ifstream input(viewPath.ToStdString(), std::ios::binary);
        json view = json::parse(input, nullptr, false);
        if (view.is_discarded() || !view.contains("nodes") || !view.contains("edges")) {
            SetStatusText("Cannot parse SEIR projection");
            return;
        }
        seirOrigins_.clear();
        auto design = std::make_shared<Design>(BuildSeirDesign(view, &seirOrigins_));
        RankDesign(*design);
        OrderColumns(*design);
        MeasureAndPlace(*design);
        RouteDesign(*design);
        std::string sourceError;
        const auto sourceSnapshot = sigflow::sync::Snapshot::Load(lastPath_.ToStdString(wxConvUTF8), &sourceError);
        if (sourceError.empty()) {
            seirSourcePath_ = lastPath_.ToStdString(wxConvUTF8);
            seirSourceSha_ = sourceSnapshot.sha256;
        } else {
            seirSourcePath_.clear();
            seirSourceSha_.clear();
        }
        seirCanvas_->SetDesign(design);
        seirStale_ = false;
        const int page = book_->FindPage(seirCanvas_);
        book_->SetPageText(page, "SEIR (read-only)");
        book_->SetSelection(page);
        SetStatusText(wxString::Format("SEIR read-only: %d nodes, %d wires (subset projection)",
                                       static_cast<int>(design->nodes.size()),
                                       static_cast<int>(design->edges.size())));
    }

    /// SEIR canvas selection -> source origin (read-only; no graph edits).
    void SyncSeirSource(int index) {
        if (seirStale_ || !DiskSnapshotCurrent()) {
            MarkSeirStale("source changed; rebuild projection");
            return;
        }
        const Design* d = seirCanvas_ ? seirCanvas_->DesignPtr() : nullptr;
        if (!d || index < 0 || index >= static_cast<int>(d->nodes.size())) return;
        const Node& node = d->nodes[static_cast<size_t>(index)];
        const auto found = seirOrigins_.find(node.subject);
        if (found == seirOrigins_.end()) {
            SetSourceInfo("SEIR node has no source origin");
            return;
        }
        const SeirOrigin& origin = found->second;
        const wxString target = wxFileName::FileName(wxString::FromUTF8(origin.file)).GetFullName();
        bool switched = false;
        for (const auto& file : sourceMap_.sources().files()) {
            const wxString candidate =
                wxFileName::FileName(wxString::FromUTF8(file.path)).GetFullName();
            if (candidate == target) {
                ShowSourceFile(file.norm);
                switched = true;
                break;
            }
        }
        if (!switched && !sourceMap_.sources().empty()) {
            SetSourceInfo("SEIR origin is in " + wxString::FromUTF8(origin.file) +
                          " (not in current source set)");
            return;
        }
        if (sourceBytes_.empty()) return;
        const size_t start = Utf8ByteToChar(sourceBytes_, static_cast<size_t>(origin.start));
        const size_t end = Utf8ByteToChar(sourceBytes_, static_cast<size_t>(origin.end));
        sourceCtrl_->SetSelection(static_cast<long>(start), static_cast<long>(end));
        sourceCtrl_->ShowPosition(static_cast<long>(start));
        highlightTimer_.StartOnce(1600);
        SetSourceInfo("SEIR " + wxString::FromUTF8(node.type) + "  " +
                      wxString::FromUTF8(origin.file) + ":" +
                      wxString::Format("%d-%d", origin.start, origin.end) + "  (read-only)");
    }

    void OnReplaceOp(wxCommandEvent&) {
        const Design* d = canvas_->DesignPtr();
        const int selected = canvas_->Selected();
        if (!d || selected < 0 || selected >= static_cast<int>(d->nodes.size())) {
            SetStatusText("Select a cell first");
            return;
        }
        const Node& node = d->nodes[selected];
        const std::string marker = "|cell|";
        const size_t at = node.subject.find(marker);
        if (at == std::string::npos) {
            SetStatusText("Replace operator needs a cell selection");
            return;
        }
        const std::string cell = node.subject.substr(at + marker.size());
        wxArrayString choices;
        for (const char* op : {"-", "+", "&", "|", "^", "~^"}) choices.Add(op);
        wxSingleChoiceDialog dialog(this, "New operator for " + wxString::FromUTF8(cell),
                                    "Replace operator", choices);
        if (dialog.ShowModal() != wxID_OK) return;
        const wxString op = choices[dialog.GetSelection()];
        const wxString intentArgs = "--intent replace-op --cell " + QuoteArg(wxString::FromUTF8(cell)) +
                                    " --new-op " + QuoteArg(op);
        const wxString liftArgs =
            "--intent replace-op --cell " + QuoteArg(wxString::FromUTF8(cell));
        RunIntent(intentArgs, liftArgs, "replace-op candidates");
    }

    /// 候选求解放到独立进程；Esc 可取消，旧结果不会覆盖新源码。
    void StartPatchAsync(const PatchContext& context, const wxString& intentArgs,
                         const wxString& title, const std::string& sourceBytes) {
        const Design* d = canvas_->DesignPtr();
        if (!d) return;
        const wxString cmd = BuildPatchCommand(context, lastPath_,
                                               wxString::FromUTF8(d->full_name), intentArgs);
        auto process = std::make_unique<wxProcess>(this, idPatchProcess);
        process->Redirect();
        const long pid = wxExecute(cmd, wxEXEC_ASYNC, process.get());
        if (pid == 0) {
            wxMessageBox("Cannot start the candidate solver", title, wxOK | wxICON_ERROR, this);
            return;
        }
        patchProcess_ = std::move(process);
        patchPid_ = pid;
        patchTitle_ = title;
        patchSourceBytes_ = sourceBytes;
        SetStatusText("Solving candidates... Esc cancels");
    }

    void CancelPatch() {
        if (patchPid_ == 0) return;
        wxKill(patchPid_, wxSIGKILL, nullptr, wxKILL_CHILDREN);
        patchPid_ = 0;
        if (patchProcess_) {
            patchProcess_->Detach();
            patchProcess_.release();
        }
        SetStatusText("Candidate solve cancelled");
    }

    void OnPatchFinished(wxProcessEvent&) {
        auto process = std::move(patchProcess_);
        patchPid_ = 0;
        std::string output;
        if (process) {
            auto drain = [](wxInputStream* stream, std::string* out) {
                if (!stream) return;
                char buffer[4096];
                while (stream->CanRead()) {
                    stream->Read(buffer, sizeof(buffer));
                    const size_t count = stream->LastRead();
                    if (count == 0) break;
                    out->append(buffer, count);
                }
            };
            drain(process->GetInputStream(), &output);
            drain(process->GetErrorStream(), &output);
            completedJobs_.push_back(std::move(process));
        }
        std::string jsonLine;
        std::istringstream stream(output);
        std::string line;
        while (std::getline(stream, line)) {
            if (!line.empty() && line[0] == '{') { jsonLine = line; break; }
        }
        json doc = json::parse(jsonLine, nullptr, false);
        if (doc.is_discarded() || !doc.contains("candidates")) {
            SetStatusText("Candidate solver returned no result");
            if (!output.empty())
                wxMessageBox(wxString::FromUTF8(output).Right(1200), patchTitle_,
                             wxOK | wxICON_WARNING, this);
            return;
        }
        CandidateDialog dialog(this, doc, patchTitle_, patchSourceBytes_);
        if (dialog.ShowModal() != wxID_OK) return;
        const int index = dialog.Selected();
        const auto& candidates = doc["candidates"];
        if (index < 0 || index >= static_cast<int>(candidates.size())) return;
        const auto& candidate = candidates[index];
        if (!candidate.value("accepted", false)) return;
        const std::string file = candidate.value("file", std::string());
        const std::string hash = candidate.value("sha256", std::string());
        if (file.empty() || hash.empty()) return;
        ApplyPatchFile(wxString::FromUTF8(file), hash);
    }

    void ApplyPatchFile(const wxString& candidate, const std::string& expectedHash) {
        if (!SourceSnapshotCurrent()) {
            wxMessageBox("Source changed since the graph was built; rebuild first.",
                         "rewire", wxOK | wxICON_WARNING, this);
            return;
        }
        std::ifstream input(fs::u8path(candidate.ToStdString()), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        if (!input || !sf_txn::CandidateMatches(bytes, expectedHash)) {
            wxMessageBox("Candidate changed since validation; generate it again.",
                         "rewire", wxOK | wxICON_WARNING, this);
            return;
        }
        std::string journalError;
        currentTxn_ = sf_txn::Journal{};
        currentTxn_.id = "txn-" + std::to_string(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count()) +
            "-" + std::to_string(wxGetProcessId());
        currentTxn_.state = "prepared";
        currentTxn_.candidate_sha256 = expectedHash;
        currentTxn_.baseline = diskSourceSignature_;
        currentTxn_.entries.push_back({lastPath_.ToStdString(), "",
                                       sigflow::sync::Sha256Hex(bytes)});
        if (!sf_txn::Write(currentTxn_, sf_txn::DefaultDir(), &currentTxnFile_, &journalError)) {
            wxMessageBox("Cannot write transaction journal: " + wxString::FromUTF8(journalError),
                         "apply", wxOK | wxICON_ERROR, this);
            return;
        }
        fs::path backup;
        std::string error;
        if (!AtomicReplace(fs::u8path(lastPath_.ToStdString()), bytes,
                           [this] { return SourceSnapshotCurrent(); }, &backup, &error)) {
            currentTxn_.state = "failed";
            sf_txn::Write(currentTxn_, sf_txn::DefaultDir(), nullptr, nullptr);
            sf_txn::Remove(currentTxnFile_);
            wxMessageBox("apply failed: " + wxString::FromUTF8(error),
                         "rewire", wxOK | wxICON_ERROR, this);
            return;
        }
        currentTxn_.state = "applied";
        currentTxn_.entries[0].backup = backup.string();
        sf_txn::Write(currentTxn_, sf_txn::DefaultDir(), nullptr, nullptr);
        Load(lastPath_);
        pendingEditBackup_ = backup;
        pendingEditHash_ = expectedHash;
        pendingEditPath_ = lastPath_;
        if (!activeBuild_) { RollbackPendingEdit(); return; }
        SetStatusText("rewire applied; backup: " + wxString(backup.wstring()));
    }

    /// 码 → 图：光标位置 → 最内层对象 → 选中对应节点。
    void OnSourceCursor(wxEvent& event) {
        // Let the native text control finish mouse-up (including release of
        // mouse capture and caret placement) even when no mapping is available.
        event.Skip();
        if (!hasSourceMap_ || sourceDriven_ || !sourceCtrl_) return;
        const Design* d = canvas_->DesignPtr();
        if (d == nullptr) return;
        const long pos = sourceCtrl_->GetInsertionPoint();
        if (pos < 0) return;
        const size_t byteOffset = Utf8CharToByte(sourceBytes_, static_cast<size_t>(pos));
        const auto hits =
            sourceMap_.LocateAt(static_cast<uint32_t>(byteOffset), currentFile_);
        std::vector<int> candidates;
        for (const sigflow::sync::Entry* hit : hits) {
            if (hit->subject.module != d->full_name) continue;
            for (size_t i = 0; i < d->nodes.size(); ++i) {
                if (d->nodes[i].subject == hit->subject.key() &&
                    std::find(candidates.begin(), candidates.end(), static_cast<int>(i)) ==
                        candidates.end())
                    candidates.push_back(static_cast<int>(i));
            }
        }
        int best = -1;
        if (candidates.size() == 1) {
            best = candidates.front();
        } else if (candidates.size() > 1) {
            wxArrayString choices;
            for (int index : candidates) {
                const Node& node = d->nodes[index];
                choices.Add(wxString::Format("%s  [%s]", wxString::FromUTF8(node.name),
                                             wxString::FromUTF8(node.type)));
            }
            wxSingleChoiceDialog picker(this, "Multiple graph objects cover this byte",
                                        "Code to graph", choices);
            if (picker.ShowModal() != wxID_OK) return;
            best = candidates[picker.GetSelection()];
        }
        if (best < 0) {
            SetSourceInfo(wxString::Format("byte %d  -  no graph object here", static_cast<int>(byteOffset)));
            return;
        }
        sourceDriven_ = true;       // 避免再把文本选区改回去
        canvas_->SelectNode(best, true);
        sourceDriven_ = false;
    }

    /// 源文件集合在磁盘上变了：只报 stale，不自动重综合。
    void OnStaleTimer(wxTimerEvent&) {
        if (!hasSourceMap_ || staleReported_ || sourceMap_.sources().empty()) return;
        sigflow::sync::SourceSet fresh;
        for (const auto& file : sourceMap_.sources().files()) {
            std::string err;
            sigflow::sync::Snapshot snap = sigflow::sync::Snapshot::Load(file.path, &err);
            if (err.empty()) fresh.Add(std::move(snap));
        }
        if (fresh.files().size() == sourceMap_.sources().files().size() &&
            sigflow::sync::SignatureOf(fresh) == diskSourceSignature_) return;
        staleReported_ = true;
        MarkSeirStale("source changed on disk");
        SetSourceInfo(wxString::Format(
            "STALE - source changed on disk (%d file(s)); F5 to rebuild the graph",
            static_cast<int>(sourceMap_.sources().files().size())));
    }

    void OnTreeSelection(wxTreeEvent& event) {
        if (syncing_) return;
        auto* data = dynamic_cast<NodeItemData*>(tree_->GetItemData(event.GetItem()));
        if (data == nullptr) return;
        canvas_->SelectNode(data->Index(), true);
    }

    void OnFind(wxCommandEvent&) {
        const Design* d = canvas_->DesignPtr();
        if (d == nullptr) return;
        const wxString query = wxGetTextFromUser("Find node (case-insensitive substring):", "Find", "", this);
        if (query.empty()) return;
        const wxString lower = query.Lower();
        for (size_t i = 0; i < d->nodes.size(); ++i) {
            if (wxString::FromUTF8(d->nodes[i].name).Lower().Find(lower) != wxNOT_FOUND) {
                canvas_->SelectNode(static_cast<int>(i), true);
                return;
            }
        }
        SetStatusText(wxString::Format("not found: %s", query));
    }

    void OnExportPng(wxCommandEvent&) {
        const Design* d = canvas_->DesignPtr();
        if (d == nullptr) return;
        const wxString path = wxFileSelector("Export PNG", "", "", "png", "PNG (*.png)|*.png",
                                             wxFD_SAVE | wxFD_OVERWRITE_PROMPT, this);
        if (path.empty()) return;
        const int w = std::max(1, static_cast<int>(d->width));
        const int h = std::max(1, static_cast<int>(d->height));
        wxBitmap bmp(w, h, 24);
        {
            wxMemoryDC dc(bmp);
            dc.SetBackground(wxBrush(kBg));
            dc.Clear();
            std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
            if (gc) DrawDesign(gc.get(), *d, wxString::FromUTF8("RTL: " + d->name));
        }
        if (bmp.ConvertToImage().SaveFile(path, wxBITMAP_TYPE_PNG)) {
            SetStatusText(wxString::Format("exported %s (%dx%d)", path, w, h));
        } else {
            wxMessageBox("could not write " + path, "Export failed", wxOK | wxICON_ERROR, this);
        }
    }

    void OnOpen(wxCommandEvent&) {
        const wxString path = wxFileSelector("Open Verilog", "", "", "v",
                                             "Verilog (*.v;*.sv)|*.v;*.sv|All files (*.*)|*.*",
                                             wxFD_OPEN | wxFD_FILE_MUST_EXIST, this);
        if (path.empty()) return;
        std::vector<wxString> sources{path};
        sources.insert(sources.end(), extraSources_.begin(), extraSources_.end());
        OpenSourcesInSingleGraph(sources);
        Load(path);
    }

public:
    void OpenSourcesInSingleGraph(const std::vector<wxString>& sources) {
        if (sources.empty()) return;
        try {
        auto toUtf8Path = [](const fs::path& p) -> std::string {
            return wxString(p.wstring()).ToStdString(wxConvUTF8);
        };
        fs::path root = fs::path(sources.front().wc_str()).parent_path();
        bool hasSv = false;
        for (const auto& source : sources) {
            const fs::path sourcePath = fs::path(source.wc_str());
            const std::string ext = sourcePath.extension().string();
            if (ext == ".sv" || ext == ".SV" || ext == ".svh" || ext == ".SVH") hasSv = true;
            const fs::path sourceDir = sourcePath.parent_path();
            while (!root.empty()) {
                const fs::path rel = fs::relative(sourceDir, root);
                if (!rel.empty() && *rel.begin() != "..") break;
                const fs::path parent = root.parent_path();
                if (parent == root) { root.clear(); break; }
                root = parent;
            }
        }
        if (root.empty()) {
            wxMessageBox("Project sources must be on the same volume.",
                         "Project source paths", wxOK | wxICON_WARNING, this);
            return;
        }
        json project;
        project["schema"] = "sigflow.sgraph-project/1";
        project["root"] = toUtf8Path(root);
        project["files"] = json::array();
        project["language"] = hasSv ? "systemverilog" : "verilog-2005";
        project["device"] = "generic";
        project["synth"]["id"] = "hier-proc-optclean";
        project["synth"]["passes"] = {"hierarchy -check -top {top}", "proc", "opt_expr", "opt_clean"};
        project["include_dirs"] = projectIncludes_;
        std::string sourceText;
        std::regex modulePattern(R"(\bmodule\s+([A-Za-z_$][A-Za-z0-9_$]*))");
        std::regex instancePattern(R"re(\b([A-Za-z_$][A-Za-z0-9_$]*)\s+[A-Za-z_$][A-Za-z0-9_$]*\s*\()re");
        std::set<std::string> modules, instantiated;
        for (const auto& source : sources) {
            const fs::path sourcePath = fs::path(source.wc_str());
            const fs::path relative = fs::relative(sourcePath, root);
            if (relative.empty() || *relative.begin() == "..") {
                wxMessageBox("A source file is outside the selected project root.",
                             "Project source paths", wxOK | wxICON_WARNING, this);
                return;
            }
            project["files"].push_back(toUtf8Path(relative.generic_wstring()));
            std::ifstream input(sourcePath, std::ios::binary);
            std::string text((std::istreambuf_iterator<char>(input)), {});
            sourceText += "\n" + text;
            for (std::sregex_iterator it(text.begin(), text.end(), modulePattern), end;
                 it != end; ++it) modules.insert((*it)[1].str());
        }
        for (std::sregex_iterator it(sourceText.begin(), sourceText.end(), instancePattern), end;
             it != end; ++it) instantiated.insert((*it)[1].str());
        std::vector<std::string> tops;
        for (const auto& module : modules)
            if (!instantiated.count(module)) tops.push_back(module);
        std::string top = projectTop_;
        if (top.empty() && tops.size() == 1) top = tops.front();
        if (top.empty()) {
            if (tops.empty()) {
                wxMessageBox("Could not infer a top module from these sources.",
                             "Top module", wxOK | wxICON_ERROR, this);
                return;
            }
            wxArrayString choices;
            for (const auto& item : tops) choices.Add(wxString::FromUTF8(item));
            wxSingleChoiceDialog choose(this, "Choose the design top module:",
                                        "Open single graph", choices);
            if (choose.ShowModal() != wxID_OK) return;
            top = tops[static_cast<size_t>(choose.GetSelection())];
        }
        project["top"] = top;
        project["defines"] = projectDefines_;
        static unsigned long graphSession = 0;
        const fs::path work = fs::temp_directory_path() /
            ("rtlviewer-single-graph-" + std::to_string(wxGetProcessId()) + "-" +
             std::to_string(++graphSession));
        std::error_code ec;
        fs::create_directories(work, ec);
        if (ec) {
            wxMessageBox("Could not create the graph editor session directory.",
                         "Open single graph", wxOK | wxICON_ERROR, this);
            return;
        }
        const fs::path config = work / "project.json";
        { std::ofstream out(config, std::ios::binary); out << project.dump(2); }
        // Host the editable single graph inside this window instead of opening a
        // second one: the notebook's "RTL" page becomes the graph editor and the
        // synthesized netlist keeps its own page next to it.
        if (sgView_) {
            for (size_t index = 0; index < book_->GetPageCount(); ++index) {
                if (book_->GetPage(index) == sgView_) { book_->DeletePage(index); break; }
            }
            sgView_ = nullptr;
        }
        auto* view = CreateSingleGraphView(book_, wxString(config.wstring()),
                                           wxString((work / "session").wstring()), "");
        if (!view) return;
        sgView_ = view;
        book_->InsertPage(std::min<size_t>(1, book_->GetPageCount()), view, "RTL (editable)", false);
        book_->SetSelection(0);
        Layout();
        SetStatusText("RTL overview ready; double-click a module or block to enter editable gates");
#if defined(RTLVIEWER_ENABLE_WORKBENCH)
        if (rtlProjectService_ && workbenchPanel_) {
            std::string err;
            const std::string rootUtf8 = toUtf8Path(root);
            const std::string projFile = toUtf8Path(root / "sigflow.project");
            if (!rtlProjectService_->CreateEmptyProject(rootUtf8, projFile, err)) {
                rtlProjectService_->OpenProject(projFile, err);
            }
            std::vector<std::string> rtlFiles;
            for (const auto& s : sources) rtlFiles.push_back(s.ToStdString(wxConvUTF8));
            rtlProjectService_->ImportFiles(rtlFiles, eda::rtl::SourceRole::Design, err);
            rtlProjectService_->ReindexIncremental();
            workbenchPanel_->RefreshFromProject();
        }
#endif
        } catch (const std::exception& e) {
            SetStatusText(wxString::FromUTF8(std::string("Open single graph failed: ") + e.what()));
        }
    }

#if defined(RTLVIEWER_ENABLE_WORKBENCH)
    void SwitchToWorkbenchTab() {
        if (!book_ || !workbenchPanel_) return;
        for (size_t i = 0; i < book_->GetPageCount(); ++i) {
            if (book_->GetPage(i) == workbenchPanel_) {
                book_->SetSelection(i);
                break;
            }
        }
    }

    void LoadRtlProjectIntoMainTabs() {
        if (!rtlProjectService_) return;
        const auto& model = rtlProjectService_->Model();
        std::string topName;
        for (const auto& t : model.topModules) {
            if (t.topId == model.activeTopId) {
                topName = t.moduleName;
                break;
            }
        }
        std::unordered_map<std::string, const eda::rtl::SourceFileEntry*> byId;
        for (const auto& f : model.files) byId[f.id] = &f;
        std::vector<eda::rtl::FileId> feedFiles = rtlProjectService_->GetReachableFilesForActiveTop();
        if (feedFiles.empty()) {
            for (const auto& f : model.files) {
                if (f.enabled) feedFiles.push_back(f.id);
            }
        }
        std::vector<wxString> sources;
        bool hasSv = false;
        for (const auto& fid : feedFiles) {
            auto it = byId.find(fid);
            if (it == byId.end()) continue;
            const auto* f = it->second;
            if (!f->enabled || f->role == eda::rtl::SourceRole::Header) continue;
            if (f->language == eda::rtl::LanguageStd::SystemVerilog2012) hasSv = true;
            sources.push_back(wxString::FromUTF8(f->absolutePath));
        }
        if (sources.empty()) return;

        projectTop_ = topName;
        projectIncludes_ = model.compileConfig.includeDirs;
        projectDefines_.clear();
        for (const auto& d : model.compileConfig.defines) {
            projectDefines_.push_back(d.second.empty() ? d.first : (d.first + "=" + d.second));
        }
        extraSources_.assign(sources.begin() + 1, sources.end());

        // Open the new editable single-graph RTL view first (same schema as Frame::OnOpen).
        bool openedSingleGraph = false;
        auto toUtf8Path = [](const fs::path& p) -> std::string {
            return wxString(p.wstring()).ToStdString(wxConvUTF8);
        };
        if (!topName.empty()) {
            fs::path root = !model.rootDir.empty()
                                ? fs::u8path(model.rootDir)
                                : fs::path(sources.front().wc_str()).parent_path();
            for (const auto& s : sources) {
                const fs::path sourceDir = fs::path(s.wc_str()).parent_path();
                while (!root.empty()) {
                    const fs::path rel = fs::relative(sourceDir, root);
                    if (!rel.empty() && *rel.begin() != "..") break;
                    const fs::path parent = root.parent_path();
                    if (parent == root) { root.clear(); break; }
                    root = parent;
                }
            }
            if (!root.empty()) {
                json project = json::object();
                project["schema"] = "sigflow.sgraph-project/1";
                project["root"] = toUtf8Path(root);
                project["files"] = json::array();
                project["language"] = hasSv ? "systemverilog" : "verilog-2005";
                project["device"] = "generic";
                project["synth"]["id"] = "hier-proc-optclean";
                project["synth"]["passes"] = {"hierarchy -check -top {top}", "proc", "opt_expr", "opt_clean"};
                project["top"] = topName;
                project["defines"] = projectDefines_;
                project["include_dirs"] = projectIncludes_;
                for (const auto& s : sources) {
                    const fs::path rel = fs::relative(fs::path(s.wc_str()), root);
                    project["files"].push_back(toUtf8Path(rel.generic_wstring()));
                }
                static unsigned long graphSession = 0;
                const fs::path work = fs::temp_directory_path() /
                    ("rtlviewer-single-graph-" + std::to_string(wxGetProcessId()) + "-" +
                     std::to_string(++graphSession));
                std::error_code ec;
                if (fs::create_directories(work, ec) && !ec) {
                    const fs::path config = work / "project.json";
                    { std::ofstream out(config, std::ios::binary); out << project.dump(2); }
                    if (sgView_) {
                        for (size_t index = 0; index < book_->GetPageCount(); ++index) {
                            if (book_->GetPage(index) == sgView_) { book_->DeletePage(index); break; }
                        }
                        sgView_ = nullptr;
                    }
                    if (auto* view = CreateSingleGraphView(book_, wxString(config.wstring()),
                                                           wxString((work / "session").wstring()), "")) {
                        sgView_ = view;
                        book_->InsertPage(std::min<size_t>(1, book_->GetPageCount()), view, "RTL (editable)", false);
                        book_->SetSelection(0);
                        Layout();
                        openedSingleGraph = true;
                        SetStatusText("RTL overview ready; double-click a module or block to enter editable gates");
                    }
                }
            }
        }
        Load(sources.front());
        if (book_ && book_->GetPageCount() > 0 && openedSingleGraph) book_->SetSelection(0);
    }

    void OnOpenRtlProject(wxCommandEvent&) {
        wxFileDialog dlg(this, "Open Multi-RTL Project", "", "",
                         "SigFlow Project (sigflow.project;*.json)|sigflow.project;*.json|All files (*.*)|*.*",
                         wxFD_OPEN | wxFD_FILE_MUST_EXIST);
        if (dlg.ShowModal() != wxID_OK || !rtlProjectService_) return;
        std::string err;
        if (!rtlProjectService_->OpenProject(dlg.GetPath().ToStdString(wxConvUTF8), err)) {
            wxMessageBox(wxString::FromUTF8(err), "Open Multi-RTL Project", wxOK | wxICON_ERROR, this);
            return;
        }
        rtlProjectService_->ReindexIncremental();
        if (workbenchPanel_) workbenchPanel_->RefreshFromProject();
        LoadRtlProjectIntoMainTabs();
    }

    void OnImportRtlFiles(wxCommandEvent&) {
        wxFileDialog dlg(this, "Import RTL Files", "", "",
                         "RTL files (*.v;*.sv;*.vh;*.svh)|*.v;*.sv;*.vh;*.svh|All files (*.*)|*.*",
                         wxFD_OPEN | wxFD_FILE_MUST_EXIST | wxFD_MULTIPLE);
        if (dlg.ShowModal() != wxID_OK || !rtlProjectService_) return;
        wxArrayString paths;
        dlg.GetPaths(paths);
        if (paths.IsEmpty()) return;
        std::vector<std::string> files;
        for (const auto& p : paths) files.push_back(p.ToStdString(wxConvUTF8));
        std::string err;
        if (rtlProjectService_->Model().rootDir.empty()) {
            const fs::path root = fs::path(paths[0].wc_str()).parent_path();
            const std::string rootUtf8 = wxString(root.wstring()).ToStdString(wxConvUTF8);
            const std::string projUtf8 = wxString((root / "sigflow.project").wstring()).ToStdString(wxConvUTF8);
            rtlProjectService_->CreateEmptyProject(rootUtf8, projUtf8, err);
        }
        rtlProjectService_->ImportFiles(files, eda::rtl::SourceRole::Design, err);
        rtlProjectService_->ReindexIncremental();
        if (workbenchPanel_) workbenchPanel_->RefreshFromProject();
        LoadRtlProjectIntoMainTabs();
    }

    void OnImportFilelist(wxCommandEvent&) {
        wxFileDialog dlg(this, "Import .f Filelist", "", "",
                         "Filelist (*.f;*.flist)|*.f;*.flist|All files (*.*)|*.*",
                         wxFD_OPEN | wxFD_FILE_MUST_EXIST);
        if (dlg.ShowModal() != wxID_OK || !rtlProjectService_) return;
        const std::string flistPath = dlg.GetPath().ToStdString(wxConvUTF8);
        std::string err;
        if (rtlProjectService_->Model().rootDir.empty()) {
            const fs::path root = fs::path(dlg.GetPath().wc_str()).parent_path();
            const std::string rootUtf8 = wxString(root.wstring()).ToStdString(wxConvUTF8);
            const std::string projUtf8 = wxString((root / "sigflow.project").wstring()).ToStdString(wxConvUTF8);
            rtlProjectService_->CreateEmptyProject(rootUtf8, projUtf8, err);
        }
        if (!rtlProjectService_->ImportFilelist(flistPath, err)) {
            wxMessageBox(wxString::FromUTF8(err), "Import .f Filelist", wxOK | wxICON_ERROR, this);
            return;
        }
        rtlProjectService_->ReindexIncremental();
        if (workbenchPanel_) workbenchPanel_->RefreshFromProject();
        LoadRtlProjectIntoMainTabs();
    }
#else
    void OnOpenRtlProject(wxCommandEvent&) {
        wxFileDialog dlg(this, "Open Project JSON", "", "",
                         "Project JSON (*.json)|*.json|All files (*.*)|*.*",
                         wxFD_OPEN | wxFD_FILE_MUST_EXIST);
        if (dlg.ShowModal() != wxID_OK) return;
        std::ifstream in(fs::path(dlg.GetPath().wc_str()), std::ios::binary);
        json doc = json::parse(in, nullptr, false);
        if (!doc.is_object() || !doc.contains("files") || !doc["files"].is_array()) {
            wxMessageBox("Invalid project JSON (expected a 'files' array).", "Open Project", wxOK | wxICON_ERROR, this);
            return;
        }
        const fs::path base = fs::path(dlg.GetPath().wc_str()).parent_path();
        std::vector<wxString> sources;
        for (const auto& f : doc["files"]) {
            if (!f.is_string()) continue;
            fs::path fp = fs::u8path(f.get<std::string>());
            if (fp.is_relative()) fp = base / fp;
            sources.push_back(wxString(fp.wstring()));
        }
        if (sources.empty()) return;
        projectTop_ = doc.value("top", std::string());
        extraSources_.assign(sources.begin() + 1, sources.end());
        OpenSourcesInSingleGraph(sources);
        Load(sources.front());
    }

    void OnImportRtlFiles(wxCommandEvent&) {
        wxFileDialog dlg(this, "Import RTL Files", "", "",
                         "RTL files (*.v;*.sv;*.vh;*.svh)|*.v;*.sv;*.vh;*.svh|All files (*.*)|*.*",
                         wxFD_OPEN | wxFD_FILE_MUST_EXIST | wxFD_MULTIPLE);
        if (dlg.ShowModal() != wxID_OK) return;
        wxArrayString paths;
        dlg.GetPaths(paths);
        if (paths.IsEmpty()) return;
        std::vector<wxString> sources;
        for (const auto& p : paths) sources.push_back(p);
        extraSources_.assign(sources.begin() + 1, sources.end());
        OpenSourcesInSingleGraph(sources);
        Load(sources.front());
    }

    void OnImportFilelist(wxCommandEvent&) {
        wxFileDialog dlg(this, "Import .f Filelist", "", "",
                         "Filelist (*.f;*.flist)|*.f;*.flist|All files (*.*)|*.*",
                         wxFD_OPEN | wxFD_FILE_MUST_EXIST);
        if (dlg.ShowModal() != wxID_OK) return;
        const fs::path flist = fs::path(dlg.GetPath().wc_str());
        const fs::path base = flist.parent_path();
        std::ifstream in(flist);
        std::vector<wxString> sources;
        std::string line;
        while (std::getline(in, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
            size_t s = 0;
            while (s < line.size() && (line[s] == ' ' || line[s] == '\t')) ++s;
            line = line.substr(s);
            if (line.empty() || line[0] == '#' || line.rfind("//", 0) == 0 || line[0] == '+') continue;
            fs::path fp = fs::u8path(line);
            if (fp.is_relative()) fp = base / fp;
            if (fs::exists(fp)) sources.push_back(wxString(fp.wstring()));
        }
        if (sources.empty()) return;
        extraSources_.assign(sources.begin() + 1, sources.end());
        OpenSourcesInSingleGraph(sources);
        Load(sources.front());
    }
#endif

    /// 循环同一节点的多个源码候选（合并单元/共享表达式）。
    void NextSourceCandidate() {
        const Design* d = canvas_->DesignPtr();
        const int index = canvas_->Selected();
        if (!d || index < 0 || index >= static_cast<int>(d->nodes.size())) return;
        const auto spans = sourceMap_.SpansOf(d->nodes[index].subject);
        if (spans.size() <= 1) {
            SetStatusText("This node has a single source candidate");
            return;
        }
        spanNode_ = index;
        spanCursor_ = (spanCursor_ + 1) % spans.size();
        SyncSourceToSelection(index);
    }

    void FinalizeHistory() {
        if (pendingHistory_) {
            if (historyDirection_ < 0) {
                if (!undoStack_.empty()) undoStack_.pop_back();
                redoStack_.push_back(*pendingHistory_);
            } else if (historyDirection_ > 0) {
                if (!redoStack_.empty()) redoStack_.pop_back();
                undoStack_.push_back(*pendingHistory_);
            }
            pendingHistory_.reset();
            historyDirection_ = 0;
            return;
        }
        if (pendingEditBackup_.empty()) return;
        bool beforeOk = false;
        const std::string before = sf_txn::ReadFile(pendingEditBackup_, &beforeOk);
        const std::string after = sf_txn::ReadFile(fs::u8path(lastPath_.ToStdString()));
        if (beforeOk && !before.empty()) {
            undoStack_.push_back({fs::u8path(lastPath_.ToStdString()), before, after, "edit"});
            if (undoStack_.size() > 32) undoStack_.erase(undoStack_.begin());
            redoStack_.clear();
        }
    }

    bool ReplayHistory(bool undo) {
        if (activeBuild_ || patchPid_ != 0) {
            SetStatusText("Wait for the current build/solve to finish");
            return false;
        }
        auto& source = undo ? undoStack_ : redoStack_;
        auto& target = undo ? redoStack_ : undoStack_;
        if (source.empty()) return false;
        const HistoryEntry entry = source.back();
        const std::string current = sf_txn::ReadFile(entry.path);
        const std::string expected = undo ? entry.after : entry.before;
        if (sigflow::sync::Sha256Hex(current) != sigflow::sync::Sha256Hex(expected)) {
            wxMessageBox("Source changed outside the editor; refusing to replay history.",
                         "Undo/redo", wxOK | wxICON_WARNING, this);
            return false;
        }
        if (!SourceSnapshotCurrent()) {
            SetStatusText("Source changed since the graph was built; rebuild first");
            return false;
        }
        pendingHistory_ = entry;
        historyDirection_ = undo ? -1 : 1;
        fs::path backup;
        std::string error;
        const std::string bytes = undo ? entry.before : entry.after;
        if (!AtomicReplace(entry.path, bytes, [this] { return SourceSnapshotCurrent(); },
                           &backup, &error)) {
            pendingHistory_.reset();
            historyDirection_ = 0;
            wxMessageBox("Undo/redo failed: " + wxString::FromUTF8(error), "Undo/redo",
                         wxOK | wxICON_ERROR, this);
            return false;
        }
        pendingEditBackup_ = backup;
        pendingEditHash_ = sigflow::sync::Sha256Hex(bytes);
        pendingEditPath_ = wxString::FromUTF8(entry.path.string());
        Load(wxString::FromUTF8(entry.path.string()));
        if (!activeBuild_) RollbackPendingEdit();
        return true;
    }

    void UndoEdit() { ReplayHistory(true); }
    void RedoEdit() { ReplayHistory(false); }

    /// 源码面板内联编辑：防抖后按冻结缓冲重建，Ctrl+S 落盘。
    void OnSourceEdited(wxCommandEvent&) {
        TraceUi("text current=" + currentFile_ + " last=" + lastPath_.ToStdString() +
                " same=" + (sigflow::sync::SamePath(currentFile_, lastPath_.ToStdString()) ? "1" : "0") +
                " syncing=" + (syncing_ ? "1" : "0") + " guard=" + (sourceEditGuard_ ? "1" : "0"));
        if (syncing_ || sourceEditGuard_ || lastPath_.empty() || currentFile_.empty()) return;
        MarkSeirStale("source buffer changed");
        if (!sigflow::sync::SamePath(currentFile_, lastPath_.ToStdString(wxConvUTF8))) {
            SetStatusText("Inline editing is only enabled for the primary source");
            sourceEditGuard_ = true;
            ShowSourceFile(currentFile_);
            sourceEditGuard_ = false;
            return;
        }
        const auto utf8 = sourceCtrl_->GetValue().utf8_str();
        draftBytes_ = std::string(utf8.data(), utf8.length());
        draftPath_ = lastPath_.ToStdString(wxConvUTF8);
        sourceCtrl_->SetModified(true);
        editTimer_.StartOnce(700);
        SetStatusText("Unsaved buffer: rebuilding after pause; Ctrl+S saves");
    }

    void OnEditTimer(wxTimerEvent&) {
        TraceUi("timer draft=" + std::to_string(draftBytes_.size()));
        if (draftPath_.empty()) return;
        if (activeBuild_) {
            editTimer_.StartOnce(400);
            return;
        }
        Load(lastPath_);
    }

    void OnSaveSource(wxCommandEvent&) {
        if (draftPath_.empty()) {
            SetStatusText("No unsaved buffer");
            return;
        }
        std::ofstream out(fs::u8path(draftPath_),
                          std::ios::binary | std::ios::trunc);
        out.write(draftBytes_.data(), static_cast<std::streamsize>(draftBytes_.size()));
        out.close();
        if (!out) {
            SetStatusText("Cannot write source file");
            return;
        }
        draftPath_.clear();
        draftBytes_.clear();
        sourceCtrl_->SetModified(false);
        Load(lastPath_);
        SetStatusText("Source saved and rebuilt");
    }

    void OnEditBuffer(wxCommandEvent&) {
        if (lastPath_.empty() || !hasSourceMap_) { SetStatusText("Open and build a source file first"); return; }
        if (!draftPath_.empty() && !sigflow::sync::SamePath(draftPath_, lastPath_.ToStdString())) {
            SetStatusText("Discard the existing unsaved buffer before editing another file"); return;
        }
        if (!DiskSnapshotCurrent()) { SetStatusText("Source changed; rebuild first"); return; }
        const auto* original = sourceMap_.sources().Find(lastPath_.ToStdString());
        if (!original) { SetStatusText("Primary source not in map"); return; }
        const std::string initial = draftPath_.empty() ?
            std::string(original->bytes.begin(), original->bytes.end()) : draftBytes_;
        wxTextEntryDialog dialog(this, "Edit the primary source buffer, then press OK to rebuild.",
                                 "Unsaved source buffer", wxString::FromUTF8(initial),
                                 wxOK | wxCANCEL | wxTE_MULTILINE);
        dialog.SetSize(850, 650);
        if (dialog.ShowModal() != wxID_OK) return;
        const auto utf8 = dialog.GetValue().utf8_str();
        draftBytes_ = std::string(utf8.data(), utf8.length());
        draftPath_ = lastPath_.ToStdString();
        Load(lastPath_);
    }

    void OnDiscardBuffer(wxCommandEvent&) {
        if (draftPath_.empty()) { SetStatusText("No unsaved buffer"); return; }
        const bool reload = sigflow::sync::SamePath(draftPath_, lastPath_.ToStdString());
        draftPath_.clear(); draftBytes_.clear();
        if (reload) Load(lastPath_);
        else SetStatusText("Unsaved buffer discarded");
    }

    void OnReload(wxCommandEvent&) {
        if (!lastPath_.empty()) Load(lastPath_);
    }

    void SelfTestEnd(const std::string& result, int code) {
        selfTestTimer_.Stop();
        std::ofstream report(selfTestReport_.ToStdString(), std::ios::binary);
        report << result << '\n';
        report.close();
        std::exit(code);
    }

    void OnSelfTestTimer(wxTimerEvent&) {
        if (std::chrono::steady_clock::now() - selfTestStarted_ > std::chrono::seconds(40))
            SelfTestEnd("FAIL self-test timeout", 1);
        if (activeBuild_) return;
        { std::ofstream trace((selfTestDirectory_ + "/trace.log").ToStdString(), std::ios::app); trace << "phase " << selfTestPhase_ << "\n"; }
        const auto path = fs::u8path((selfTestDirectory_ + "/buffer.v").ToStdString());
        auto read = [](const fs::path& p) {
            std::ifstream in(p, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        };
        const std::string original = "module m(input a, output y); assign y = a; endmodule\n";
        const std::string draft = "module m(input a, output y); assign y = ~a; endmodule\n";
        if (selfTestPhase_ == 0) {
            if (!hasSourceMap_ || read(path) != original) SelfTestEnd("FAIL initial build", 1);
            draftPath_ = lastPath_.ToStdString(); draftBytes_ = draft;
            selfTestPhase_ = 1; Load(lastPath_); return;
        }
        if (selfTestPhase_ == 1) {
            const auto* snapshot = sourceMap_.sources().Find(path.string());
            if (!builtDraft_ || !hasSourceMap_ || !snapshot ||
                std::string(snapshot->bytes.begin(), snapshot->bytes.end()) != draft ||
                netlistText_.find("$not") == std::string::npos ||
                !sourceCtrl_->GetValue().Contains("~a") || read(path) != original || SourceSnapshotCurrent())
                SelfTestEnd("FAIL unsaved buffer mapping", 1);
            draftPath_.clear(); draftBytes_.clear();
            selfTestPhase_ = 2; Load(lastPath_); return;
        }
        if (selfTestPhase_ == 2) {
            if (builtDraft_ || !hasSourceMap_ || read(path) != original)
                SelfTestEnd("FAIL discard buffer", 1);
            const std::string invalid = "module broken( ;\n";
            fs::path backup;
            std::string error;
            { std::ofstream trace((selfTestDirectory_ + "/trace.log").ToStdString(), std::ios::app); trace << "prepare replace\n"; }
            if (!AtomicReplace(path, invalid, [this] { return SourceSnapshotCurrent(); }, &backup, &error))
                SelfTestEnd("FAIL prepare rollback: " + error, 1);
            { std::ofstream trace((selfTestDirectory_ + "/trace.log").ToStdString(), std::ios::app); trace << "replace done\n"; }
            selfTestPhase_ = 3;
            Load(lastPath_);
            { std::ofstream trace((selfTestDirectory_ + "/trace.log").ToStdString(), std::ios::app); trace << "load invalid returned\n"; }
            pendingEditBackup_ = backup;
            pendingEditHash_ = sigflow::sync::Sha256Hex(invalid);
            pendingEditPath_ = lastPath_;
            if (!activeBuild_) { RollbackPendingEdit(); SelfTestEnd("FAIL start invalid build", 1); }
            return;
        }
        if (selfTestPhase_ == 3) {
            if (read(path) != original || !pendingEditBackup_.empty())
                SelfTestEnd("FAIL failed-build rollback", 1);
            buildTimeoutMs_ = 100;
            selfTestPhase_ = 4; Load(selfTestDirectory_ + "/slow.v"); return;
        }
        if (selfTestPhase_ == 4) {
            if (!GetStatusBar()->GetStatusText().Contains("timed out")) SelfTestEnd("FAIL timeout", 1);
            buildTimeoutMs_ = 300000;
            selfTestPhase_ = 5; Load(wxString(path.wstring())); return;
        }
        if (selfTestPhase_ == 5) {
            if (!hasSourceMap_ || read(path) != original) SelfTestEnd("FAIL reload after timeout", 1);
            const std::string invalid = "module broken( ;\n";
            fs::path backup;
            std::string error;
            { std::ofstream trace((selfTestDirectory_ + "/trace.log").ToStdString(), std::ios::app); trace << "conflict replace start\n"; }
            if (!AtomicReplace(path, invalid, [this] { return SourceSnapshotCurrent(); }, &backup, &error))
                SelfTestEnd("FAIL prepare conflict: " + error, 1);
            { std::ofstream trace((selfTestDirectory_ + "/trace.log").ToStdString(), std::ios::app); trace << "conflict replace done\n"; }
            selfTestBackup_ = backup;
            selfTestPhase_ = 6;
            Load(lastPath_);
            { std::ofstream trace((selfTestDirectory_ + "/trace.log").ToStdString(), std::ios::app); trace << "conflict load done\n"; }
            pendingEditBackup_ = backup;
            pendingEditHash_ = sigflow::sync::Sha256Hex(invalid);
            pendingEditPath_ = lastPath_;
            if (!activeBuild_) { RollbackPendingEdit(); SelfTestEnd("FAIL start conflict build", 1); }
            std::ofstream external(path, std::ios::binary | std::ios::trunc);
            external << draft;
            external.close();
            if (!external) SelfTestEnd("FAIL inject external edit", 1);
            return;
        }
        if (selfTestPhase_ == 6) {
            if (read(path) != draft || read(selfTestBackup_) != original || !pendingEditBackup_.empty())
                SelfTestEnd("FAIL preserve external edit", 1);
            { std::ofstream out(path, std::ios::binary | std::ios::trunc); out << original; }
            selfTestPhase_ = 7; Load(wxString(path.wstring())); return;
        }
        if (selfTestPhase_ == 7) {
            if (!hasSourceMap_ || read(path) != original) SelfTestEnd("FAIL reload after conflict", 1);
            selfTestPhase_ = 8;
            Load(selfTestDirectory_ + "/slow.v");
            if (!activeBuild_ || !CancelBuild()) SelfTestEnd("FAIL cancel request", 1);
            return;
        }
        if (selfTestPhase_ == 8) {
            if (!GetStatusBar()->GetStatusText().Contains("cancelled") || !hasSourceMap_ || read(path) != original)
                SelfTestEnd("FAIL cancelled build changed active design", 1);
            selfTestPhase_ = 9; Load(wxString(path.wstring())); return;
        }
        const std::string draft2 =
            "module m(input a, output y); assign y = a + 1'b1; endmodule\n";
        const std::string draft3 =
            "module m(input a, output y); assign y = a - 1'b1; endmodule\n";
        auto applyEdit = [&](const std::string& text, int next) {
            fs::path backup;
            std::string error;
            if (!AtomicReplace(path, text, [this] { return SourceSnapshotCurrent(); },
                               &backup, &error))
                SelfTestEnd("FAIL prepare history edit: " + error, 1);
            pendingEditBackup_ = backup;
            pendingEditHash_ = sigflow::sync::Sha256Hex(text);
            pendingEditPath_ = lastPath_;
            selfTestPhase_ = next;
            Load(lastPath_);
            if (!activeBuild_) { RollbackPendingEdit(); SelfTestEnd("FAIL start history edit", 1); }
        };
        if (selfTestPhase_ == 9) {
            if (!hasSourceMap_ || read(path) != original) SelfTestEnd("FAIL reload after cancellation", 1);
            applyEdit(draft, 10);
            return;
        }
        if (selfTestPhase_ == 10) {
            if (read(path) != draft || netlistText_.find("$not") == std::string::npos ||
                undoStack_.size() != 1)
                SelfTestEnd("FAIL history entry after commit", 1);
            selfTestPhase_ = 11; UndoEdit(); return;
        }
        if (selfTestPhase_ == 11) {
            if (read(path) != original || netlistText_.find("$not") != std::string::npos ||
                !undoStack_.empty() || redoStack_.size() != 1)
                SelfTestEnd("FAIL undo did not restore source/graph", 1);
            selfTestPhase_ = 12; RedoEdit(); return;
        }
        if (selfTestPhase_ == 12) {
            if (read(path) != draft || netlistText_.find("$not") == std::string::npos ||
                undoStack_.size() != 1 || !redoStack_.empty())
                SelfTestEnd("FAIL redo did not restore source/graph", 1);
            applyEdit(draft2, 13);
            return;
        }
        if (selfTestPhase_ == 13) {
            if (read(path) != draft2 || netlistText_.find("$add") == std::string::npos ||
                undoStack_.size() != 2)
                SelfTestEnd("FAIL second history entry", 1);
            applyEdit(draft3, 14);
            return;
        }
        if (selfTestPhase_ == 14) {
            if (read(path) != draft3 || netlistText_.find("$sub") == std::string::npos ||
                undoStack_.size() != 3)
                SelfTestEnd("FAIL third history entry", 1);
            selfTestPhase_ = 15; UndoEdit(); return;
        }
        if (selfTestPhase_ == 15) {
            if (read(path) != draft2 || netlistText_.find("$add") == std::string::npos ||
                undoStack_.size() != 2 || redoStack_.size() != 1)
                SelfTestEnd("FAIL first undo of three", 1);
            selfTestPhase_ = 16; UndoEdit(); return;
        }
        if (selfTestPhase_ == 16) {
            if (read(path) != draft || netlistText_.find("$not") == std::string::npos ||
                undoStack_.size() != 1 || redoStack_.size() != 2)
                SelfTestEnd("FAIL second undo of three", 1);
            selfTestPhase_ = 17; UndoEdit(); return;
        }
        if (selfTestPhase_ == 17) {
            if (read(path) != original || undoStack_.size() != 0 || redoStack_.size() != 3)
                SelfTestEnd("FAIL third undo of three", 1);
            selfTestPhase_ = 18; RedoEdit(); return;
        }
        if (selfTestPhase_ == 18) {
            if (read(path) != draft || netlistText_.find("$not") == std::string::npos ||
                undoStack_.size() != 1 || redoStack_.size() != 2)
                SelfTestEnd("FAIL first redo of three", 1);
            selfTestPhase_ = 19; RedoEdit(); return;
        }
        if (selfTestPhase_ == 19) {
            if (read(path) != draft2 || netlistText_.find("$add") == std::string::npos ||
                undoStack_.size() != 2 || redoStack_.size() != 1)
                SelfTestEnd("FAIL second redo of three", 1);
            selfTestPhase_ = 20; RedoEdit(); return;
        }
        if (selfTestPhase_ == 20) {
            if (read(path) != draft3 || netlistText_.find("$sub") == std::string::npos ||
                undoStack_.size() != 3 || !redoStack_.empty())
                SelfTestEnd("FAIL third redo of three", 1);
            { std::ofstream out(path, std::ios::binary | std::ios::trunc); out << original; }
            selfTestPhase_ = 21;
            Load(lastPath_);
            return;
        }
        if (selfTestPhase_ == 21) {
            if (!hasSourceMap_ || read(path) != original) SelfTestEnd("FAIL restore after history", 1);
            const std::string inlineEdit =
                "module m(input a, output y); assign y = a + 1'b1; endmodule\n";
            sourceCtrl_->SetValue(wxString::FromUTF8(inlineEdit));
            selfTestPhase_ = 22;
            return;
        }
        if (selfTestPhase_ == 22) {
            if (editTimer_.IsRunning() || activeBuild_) return;
            if (!builtDraft_ || netlistText_.find("$add") == std::string::npos ||
                read(path) != original || draftPath_.empty())
                SelfTestEnd("FAIL inline source edit rebuild", 1);
            draftPath_.clear(); draftBytes_.clear();
            selfTestPhase_ = 23;
            Load(lastPath_);
            return;
        }
        if (selfTestPhase_ == 23) {
            if (!hasSourceMap_ || builtDraft_ || read(path) != original)
                SelfTestEnd("FAIL inline edit discard", 1);
            SelfTestEnd("PASS draft, mapping, discard, rollback, conflict, timeout, cancellation, undo/redo x3, inline edit", 0);
        }
    }

    enum { idFind = wxID_HIGHEST + 1, idExportPng, idUp, idCancelBuild, idEditBuffer, idDiscardBuffer,
           idReplaceOp, idSaveSource, idEditTimer, idPatchProcess, idNextSpan, idUndo, idRedo,
           idFocusSource, idHighlightTimer, idSeirView, idSeirReplaceOp,
           idStaleTimer, idBuildTimer, idBuildProcess, idSelfTestTimer, idSeirTestTimer,
           idOpenRtlProject, idImportRtlFiles, idImportFilelist };
    wxSplitterWindow* split_ = nullptr;
    wxTreeCtrl* tree_ = nullptr;
    Canvas* canvas_ = nullptr;
    wxString lastPath_;
    std::vector<wxString> extraSources_;
    std::string projectTop_;
    std::vector<std::string> projectIncludes_;
    std::vector<std::string> projectDefines_;
    std::vector<std::pair<std::string, std::string>> includedSources_;
    wxNotebook* book_ = nullptr;
    // Editable single-graph page hosted in the RTL tab (null until a project opens).
    wxWindow* sgView_ = nullptr;
    FsmCanvas* fsmCanvas_ = nullptr;
    Canvas* techmapCanvas_ = nullptr;
    Canvas* seirCanvas_ = nullptr;
    SgLibraryPanel* libraryPanel_ = nullptr;
#if defined(RTLVIEWER_ENABLE_WORKBENCH)
    std::unique_ptr<eda::rtl::RtlProjectService> rtlProjectService_;
    sigflow::workbench::RtlWorkbenchPanel* workbenchPanel_ = nullptr;
#endif
    std::map<std::string, SeirOrigin> seirOrigins_;
    bool seirStale_ = false;
    bool seirProjecting_ = false;
    std::string seirSourcePath_;
    std::string seirSourceSha_;
    bool techmapLoaded_ = false;
    std::shared_ptr<json> netlist_;
    std::vector<std::string> path_;   // module drill-down stack (empty = top)
    std::map<int, wxTreeItemId> items_;
    bool syncing_ = false;
    bool sourceEditGuard_ = false;
    wxTimer editTimer_;
    wxTimer highlightTimer_;
    int spanNode_ = -1;
    size_t spanCursor_ = 0;
    struct HistoryEntry {
        fs::path path;
        std::string before;
        std::string after;
        std::string label;
    };
    std::vector<HistoryEntry> undoStack_;
    std::vector<HistoryEntry> redoStack_;
    std::optional<HistoryEntry> pendingHistory_;
    int historyDirection_ = 0;   // -1 undo, +1 redo
    sf_txn::Journal currentTxn_;
    fs::path currentTxnFile_;
    std::unique_ptr<wxProcess> patchProcess_;
    long patchPid_ = 0;
    wxString patchTitle_;
    std::string patchSourceBytes_;

    // ---- P2：源码面板与图码同步
    wxSplitterWindow* rightSplit_ = nullptr;
    wxPanel* sourcePanel_ = nullptr;
    wxStaticText* sourceInfo_ = nullptr;
    wxTextCtrl* sourceCtrl_ = nullptr;
    wxTimer staleTimer_;
    wxTimer buildTimer_;
    wxTimer selfTestTimer_;
    wxTimer seirTestTimer_;
    bool seirTest_ = false;
    bool seirDragTest_ = false;
    std::string seirDragFrom_, seirDragTo_;
    int seirTestPhase_ = 0;
    int seirTestRetries_ = 0;
    wxString seirTestFile_, seirTestReport_;
    std::string seirTestOriginal_;
    std::chrono::steady_clock::time_point seirTestStarted_;
    bool selfTest_ = false;
    int selfTestPhase_ = 0;
    wxString selfTestDirectory_, selfTestReport_;
    fs::path selfTestBackup_;
    std::chrono::steady_clock::time_point selfTestStarted_;
    std::map<long, std::unique_ptr<wxProcess>> buildJobs_;
    std::vector<std::unique_ptr<wxProcess>> completedJobs_;
    long activeBuild_ = 0;
    long buildTimeoutMs_ = 300000;
    std::chrono::steady_clock::time_point buildStarted_;
    wxString pendingPath_;
    std::vector<wxString> pendingPaths_;
    std::string pendingSignature_;
    fs::path pendingResult_;
    bool pendingDraft_ = false, builtDraft_ = false;
    std::string pendingDraftBytes_, builtDraftBytes_, draftPath_, draftBytes_, diskSourceSignature_;
    fs::path pendingEditBackup_;
    std::string pendingEditHash_;
    wxString pendingEditPath_;
    sigflow::sync::SourceMap sourceMap_;
    std::string sourceBytes_;
    std::string sourceSignature_;
    std::string currentFile_;
    std::string netlistText_;
    bool hasSourceMap_ = false;
    bool sourceDriven_ = false;
    bool staleReported_ = false;
    unsigned long buildRevision_ = 0;
    unsigned long pendingRevision_ = 0;
    std::map<long, unsigned long> jobRevisions_;
    int lastProgressSecond_ = -1;
};

// ---------------------------------------------------------------- app
class App : public wxApp {
public:
    /// Probe: wx shows a detail-free "Unhandled exception" dialog and the
    /// exception is lost. Record what() so a failure can be diagnosed.
    static void LogException(const std::string& text) {
        std::ofstream log(fs::temp_directory_path() / "rtlviewer-exception.log",
                          std::ios::app);
        log << text << "\n";
    }
    bool OnExceptionInMainLoop() override {
        try {
            throw;
        } catch (const std::exception& error) {
            LogException(std::string("main-loop std::exception: ") + error.what());
            return false;
        } catch (...) {
            LogException("main-loop non-std exception");
            return false;
        }
    }
    void OnUnhandledException() override {
        LogException("unhandled exception outside the main loop");
    }

public:
    void OnInitCmdLine(wxCmdLineParser& parser) override {
        parser.AddParam("Verilog sources", wxCMD_LINE_VAL_STRING,
                        wxCMD_LINE_PARAM_OPTIONAL | wxCMD_LINE_PARAM_MULTIPLE);
        parser.AddOption("", "source", "Additional source", wxCMD_LINE_VAL_STRING);
        parser.AddOption("", "top", "Top module", wxCMD_LINE_VAL_STRING);
        parser.AddOption("", "include", "Include directory", wxCMD_LINE_VAL_STRING);
        parser.AddOption("", "define", "Preprocessor definition", wxCMD_LINE_VAL_STRING);
        parser.AddOption("", "build-timeout-ms", "Build timeout", wxCMD_LINE_VAL_STRING);
    }
    bool OnInit() override {
        // startup diagnostics (a WIN32 GUI app has no stdout; keep a log)
        {
            std::ofstream dbg((fs::temp_directory_path() / "rtlviewer-startup.log").string());
            dbg << "argc=" << argc << "\n";
            for (int i = 0; i < argc; ++i)
                dbg << i << ": [" << std::string(wxString(argv[i]).ToStdString()) << "]\n";
        }
        // PNG saving needs the image handlers (SaveFile would write 0 bytes).
        wxInitAllImageHandlers();

        // Headless: rtlviewer --render in.v out.png [--view rtl|fsm] [--module NAME]
        // Must run before wxApp::OnInit() (which rejects unknown options).
        if (argc >= 4 && wxString(argv[1]) == "--single-graph") {
            wxString probe;
            for (int i = 4; i + 1 < argc; ++i) {
                const wxString arg = argv[i];
                if (arg == "--sg-probe") probe = argv[i + 1];
            }
            wxFrame* frame = nullptr;
            try {
                frame = CreateSingleGraphFrame(argv[2], argv[3], probe);
            } catch (const std::exception& error) {
                std::ofstream log(fs::temp_directory_path() / "sgraph-gui-error.log");
                log << "CreateSingleGraphFrame threw: " << error.what() << "\n";
                return false;
            } catch (...) {
                std::ofstream log(fs::temp_directory_path() / "sgraph-gui-error.log");
                log << "CreateSingleGraphFrame threw an unknown exception\n";
                return false;
            }
            SetTopWindow(frame);
            frame->Show();
            return true;
        }
        if (argc >= 3 && wxString(argv[1]) == "--seir-design") {
            std::ifstream input(argv[2].ToStdString(), std::ios::binary);
            json view = json::parse(input, nullptr, false);
            if (view.is_discarded() || !view.contains("nodes") || !view.contains("edges")) {
                std::fprintf(stderr, "FAIL invalid SEIR view JSON\n");
                std::exit(2);
            }
            Design design = BuildSeirDesign(view, nullptr);
            RankDesign(design);
            OrderColumns(design);
            MeasureAndPlace(design);
            RouteDesign(design);
            std::printf("SEIR design nodes=%d edges=%d columns=%d\n",
                        static_cast<int>(design.nodes.size()),
                        static_cast<int>(design.edges.size()), design.columns);
            std::exit(0);
        }
        if (argc >= 4 && wxString(argv[1]) == "--render-sta") {
            RenderStaToFile(wxString(argv[2]), wxString(argv[3]));
            std::exit(0);   // 无头模式：用进程退出码表达结果，而不是 wxApp 的 OnInit 失败
        }
        if (argc >= 4 && wxString(argv[1]) == "--render") {
            std::string view = "rtl";
            std::string moduleName;
            int selState = -1, selTrans = -1;
            for (int i = 4; i + 1 < argc; ++i) {
                const wxString a = argv[i];
                if (a == "--view") view = wxString(argv[i + 1]).ToStdString();
                else if (a == "--module") moduleName = wxString(argv[i + 1]).ToStdString();
                else if (a == "--sel-state") selState = wxAtoi(argv[i + 1]);
                else if (a == "--sel-trans") selTrans = wxAtoi(argv[i + 1]);
            }
            RenderToFile(wxString(argv[2]), wxString(argv[3]), view, moduleName, selState, selTrans);
            std::exit(0);
        }
        if (argc >= 3 && wxString(argv[1]) == "--txn-candidate-selftest") {
            std::string error;
            const bool ok = sf_txn::SelfTestCandidate(fs::u8path(argv[2].ToStdString()), &error);
            if (!ok) std::fprintf(stderr, "FAIL %s\n", error.c_str());
            else std::printf("PASS tampered candidate refusal\n");
            std::exit(ok ? 0 : 1);
        }
        if (argc >= 3 && wxString(argv[1]) == "--txn-multifile-selftest") {
            std::string error;
            const bool ok = sf_txn::SelfTestMulti(fs::u8path(argv[2].ToStdString()), &error);
            if (!ok) std::fprintf(stderr, "FAIL %s\n", error.c_str());
            else std::printf("PASS multi-file transaction recovery\n");
            std::exit(ok ? 0 : 1);
        }
        if (argc >= 3 && wxString(argv[1]) == "--txn-failure-selftest") {
            std::string error;
            const bool ok = sf_txn::SelfTestFailure(fs::u8path(argv[2].ToStdString()), &error);
            if (!ok) std::fprintf(stderr, "FAIL %s\n", error.c_str());
            else std::printf("PASS locked-file replace refusal\n");
            std::exit(ok ? 0 : 1);
        }
        if (argc >= 3 && wxString(argv[1]) == "--txn-selftest") {
            std::string error;
            const bool ok = sf_txn::SelfTest(fs::u8path(argv[2].ToStdString()), &error);
            if (!ok) std::fprintf(stderr, "FAIL %s\n", error.c_str());
            else std::printf("PASS transaction journal/recovery\n");
            std::exit(ok ? 0 : 1);
        }
        // Headless: rtlviewer --rewire-sta in.v top signal expr workdir（拖拽路径的回归口）
        if (argc >= 7 && wxString(argv[1]) == "--rewire-sta") {
            std::string log;
            const std::string text = SynthesizeToJson(wxString(argv[2]).ToStdString(),
                                                      wxString(argv[3]).ToStdString(), &log);
            if (text.empty()) {
                std::fprintf(stderr, "synth failed: %s\n", log.c_str());
                std::exit(3);
            }
            std::string error, result;
            const wxString intentArgs =
                "--intent rewire --signal " + QuoteArg(wxString(argv[4])) +
                " --new-expr " + QuoteArg(wxString(argv[5]));
            const bool ok = RunPatchPipeline(text, wxString(argv[2]), wxString(argv[3]),
                                             intentArgs, wxString(argv[6]), &error, &result);
            if (!ok) {
                std::fprintf(stderr, "%s\n", error.c_str());
                std::exit(3);
            }
            {
                std::ofstream out((wxString(argv[6]) + "/headless_result.txt").ToStdString());
                out << result;
                out.flush();
            }
            std::exit(0);
        }

        // Worker process: keep Yosys and blocking synthesis off the GUI thread.
        if (argc >= 4 && wxString(argv[1]) == "--build-worker") {
            std::vector<std::string> extras, includes, defines;
            std::string top;
            for (int i = 4; i < argc; ++i) {
                const wxString arg = argv[i];
                if (i + 1 >= argc) std::exit(2);
                const std::string value = wxString(argv[++i]).ToStdString(wxConvUTF8);
                if (arg == "--source") extras.push_back(value);
                else if (arg == "--include") includes.push_back(value);
                else if (arg == "--define") defines.push_back(value);
                else if (arg == "--top") top = value;
                else std::exit(2);
            }
            std::string log;
            std::vector<std::pair<std::string, std::string>> usedIncludes;
            const auto text = SynthesizeToJson(wxString(argv[2]).ToStdString(wxConvUTF8), top, &log,
                                               false, false, nullptr, extras, includes, defines,
                                               &usedIncludes);
            json used = json::array();
            for (const auto& item : usedIncludes)
                used.push_back({{"path", item.first}, {"contents", item.second}});
            json result = {{"ok", !text.empty()}, {"netlist", text}, {"diagnostics", log},
                           {"includes", used}};
            std::ofstream out(fs::path(wxString(argv[3]).wc_str()), std::ios::binary);
            out << result.dump(-1, ' ', false, json::error_handler_t::replace);
            out.close();
            std::exit(out ? 0 : 2);
        }

        // Headless: rtlviewer --verify-sync in.v report.txt（校验每个图节点都有源区间）
        if (argc >= 4 && wxString(argv[1]) == "--verify-sync") {
            std::vector<wxString> extras;
            std::string top;
            std::vector<std::string> includes, defines;
            for (int i = 4; i < argc; ++i) {
                const wxString a = argv[i];
                if (a == "--source" && i + 1 < argc) extras.push_back(argv[++i]);
                else if (a == "--top" && i + 1 < argc) top = wxString(argv[++i]).ToStdString();
                else if (a == "--include" && i + 1 < argc) includes.push_back(wxString(argv[++i]).ToStdString());
                else if (a == "--define" && i + 1 < argc) defines.push_back(wxString(argv[++i]).ToStdString());
            }
            const bool ok = VerifySyncToFile(wxString(argv[2]), wxString(argv[3]), extras, top, includes, defines);
            std::exit(ok ? 0 : 3);
        }

        if (argc == 4 && wxString(argv[1]) == "--seir-gui-drag-selftest") {
            auto* frame = new Frame;
            SetTopWindow(frame);
            frame->StartSeirDragSelfTest(wxString(argv[2]), wxString(argv[3]));
            return true;
        }

        // Offscreen check of the port inspector: build the model from the real engine, construct
        // the panel without showing it, and compare its controls with the model. The report goes to
        // a file (or stdout) and the process exits with the verdict's code.
        if (argc >= 5 && wxString(argv[1]) == "--port-panel-selftest") {
            // Declared here: this file does not include the editor header, and the flag is the
            // only thing it needs from it.
            extern bool RunPortPanelSelfTest(const std::string& projectPath,
                                             const std::string& module, const std::string& port,
                                             std::string* report);
            std::string report;
            const bool ok = RunPortPanelSelfTest(wxString(argv[2]).ToStdString(),
                                                 wxString(argv[3]).ToStdString(),
                                                 wxString(argv[4]).ToStdString(), &report);
            if (argc >= 6) {
                std::ofstream out(wxString(argv[5]).ToStdString(), std::ios::binary);
                out << report << '\n';
            } else {
                std::printf("%s\n", report.c_str());
            }
            std::exit(ok ? 0 : 1);
        }

        if (argc == 4 && wxString(argv[1]) == "--seir-gui-selftest") {
            auto* frame = new Frame;
            SetTopWindow(frame);
            frame->StartSeirSelfTest(wxString(argv[2]), wxString(argv[3]));
            return true;
        }

        if (argc == 4 && wxString(argv[1]) == "--gui-selftest") {
            auto* frame = new Frame;
            SetTopWindow(frame);
            frame->StartIntegrationSelfTest(wxString(argv[2]), wxString(argv[3]));
            return true;
        }

        const bool baseOk = wxApp::OnInit();
        {
            std::ofstream dbg((fs::temp_directory_path() / "rtlviewer-startup.log").string(),
                              std::ios::app);
            dbg << "baseOnInit=" << (baseOk ? "true" : "false") << "\n";
            if (argc > 1) dbg << "argv1=[" << std::string(wxString(argv[1]).ToStdString()) << "]\n";
        }
        if (!baseOk) return false;
        auto* frame = new Frame;
        frame->Show();
        if (argc >= 2 && wxString(argv[1]).Left(2) != "--") {
            std::vector<wxString> extras;
            std::string top;
            long timeoutMs = 300000;
            std::vector<std::string> includes, defines;
            for (int i = 2; i < argc; ++i) {
                const wxString a = argv[i];
                if (a == "--top" && i + 1 < argc) { top = wxString(argv[++i]).ToStdString(); continue; }
                if (a == "--include" && i + 1 < argc) { includes.push_back(wxString(argv[++i]).ToStdString()); continue; }
                if (a == "--define" && i + 1 < argc) { defines.push_back(wxString(argv[++i]).ToStdString()); continue; }
                if (a == "--build-timeout-ms" && i + 1 < argc) { wxString(argv[++i]).ToLong(&timeoutMs); continue; }
                if (a == "--source" && i + 1 < argc) { extras.push_back(argv[++i]); continue; }
                if (a.Left(2) == "--") continue;
                extras.push_back(a);
            }
            frame->SetExtraSources(extras);
            frame->SetProjectOptions(top, includes, defines, timeoutMs);
            std::vector<wxString> allSources{argv[1]};
            allSources.insert(allSources.end(), extras.begin(), extras.end());
            frame->OpenSourcesInSingleGraph(allSources);
            frame->Load(argv[1]);
        }
        return true;
    }

private:
    static void RenderStaToFile(const wxString& reportPath, const wxString& out) {
        try {
            std::ifstream in(reportPath.ToStdString());
            if (!in) { return; }
            std::stringstream buffer;
            buffer << in.rdbuf();
            StaReport report = ParseStaReport(buffer.str(), reportPath.ToStdString());
            if (!report.valid) { return; }
            double w = 980, h = 400;
            {
                wxBitmap probe(std::max(1, static_cast<int>(w)), std::max(1, static_cast<int>(h)), 24);
                wxMemoryDC pdc(probe);
                std::unique_ptr<wxGraphicsContext> pgc(wxGraphicsContext::Create(pdc));
                if (!pgc) { return; }
                DrawSta(pgc.get(), report, wxString(), w, h);
            }
            wxBitmap bmp(std::max(1, static_cast<int>(w)), std::max(1, static_cast<int>(h)), 24);
            {
                wxMemoryDC dc(bmp);
                dc.SetBackground(wxBrush(kBg));
                dc.Clear();
                std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
                if (!gc) { return; }
                DrawSta(gc.get(), report,
                       wxString::FromUTF8("Timing: " + wxFileName(wxString::FromUTF8(report.source)).GetFullName().ToStdString()),
                       w, h);
            }
            bmp.ConvertToImage().SaveFile(out, wxBITMAP_TYPE_PNG);
        } catch (const std::exception&) {
        }
    }

    /// Headless: 校验 BuildDesign 的节点身份能被 SourceMap 解析（P2 接线的回归口）。
    static bool VerifySyncToFile(const wxString& in, const wxString& reportPath,
                                 const std::vector<wxString>& extras, const std::string& top,
                                 const std::vector<std::string>& includes,
                                 const std::vector<std::string>& defines) {
        std::ofstream out(reportPath.ToStdString(), std::ios::trunc);
        auto emit = [&](const std::string& line) { out << line << "\n"; };
        std::vector<std::string> extraPaths;
        extraPaths.reserve(extras.size());
        for (const auto& extra : extras) extraPaths.push_back(extra.ToStdString());
        std::string log;
        std::vector<std::pair<std::string, std::string>> includesRead;
        const std::string text = SynthesizeToJson(in.ToStdString(), top, &log, false, false,
                                                  nullptr, extraPaths, includes, defines, &includesRead);
        if (text.empty()) {
            emit("FAIL synth");
            emit(log);
            return false;
        }
        json netlist = json::parse(text, nullptr, false);
        if (netlist.is_discarded() || !netlist.is_object()) {
            emit("FAIL netlist parse");
            return false;
        }
        std::string err;
        for (const auto& include : includesRead) extraPaths.push_back(include.first);
        sigflow::sync::SourceSet sources = CollectSources(netlist, in.ToStdString(), extraPaths);
        if (sources.empty()) {
            emit("FAIL sources");
            return false;
        }
        sigflow::sync::BuildOptions opt;
        opt.stage = "rtl";
        opt.producer = netlist.value("creator", std::string());
        opt.passes = "hierarchy,proc,opt";
        sigflow::sync::SourceMap map = sigflow::sync::SourceMap::Build(text, sources, opt, &err);
        if (!err.empty()) {
            emit("FAIL map " + err);
            return false;
        }
        emit("files " + std::to_string(sources.files().size()));
        Design design = BuildDesign(netlist, top);
        RankDesign(design);
        OrderColumns(design);
        MeasureAndPlace(design);
        RouteDesign(design);

        int total = 0, matched = 0, coarse = 0, multi = 0, explainedNoSrc = 0, generated = 0;
        std::vector<std::string> unexpected;
        std::map<std::string, std::string> reasonOf;
        for (const auto& d : map.diagnostics()) {
            if (d.reason == "no_src" || d.reason == "sentinel" || d.reason == "generated")
                reasonOf[d.subject] = d.reason;
        }
        for (const Node& n : design.nodes) {
            if (n.subject.empty()) continue;
            ++total;
            const auto spans = map.SpansOf(n.subject);
            if (spans.empty()) {
                // opt_dff 之类 pass 会造出没有 src 的 cell：明确归类，不假装有来源。
                auto known = reasonOf.find(n.subject);
                if (known != reasonOf.end()) {
                    if (known->second == "generated") ++generated;
                    else ++explainedNoSrc;
                } else {
                    unexpected.push_back(n.id);
                }
                continue;
            }
            ++matched;
            if (spans.front()->coarse) ++coarse;
            if (spans.size() > 1) ++multi;
        }
        emit("module " + design.full_name);
        emit("spans " + std::to_string(map.stats().entries) + " ambiguous " +
             std::to_string(map.stats().ambiguous));
        emit("nodes " + std::to_string(total) + " mapped " + std::to_string(matched) +
             " block_level " + std::to_string(coarse) + " multi_candidate " +
             std::to_string(multi) + " no_src " + std::to_string(explainedNoSrc) +
             " generated " + std::to_string(generated));
        int edges = 0, edgesWithDriver = 0, edgesUnresolved = 0;
        for (const Edge& e : design.edges) {
            ++edges;
            auto bit = map.bits().find(e.bitkey);
            if (bit != map.bits().end() && !bit->second.owners.empty()) ++edgesWithDriver;
            else ++edgesUnresolved;
        }
        emit("edges " + std::to_string(edges) + " with_driver " +
             std::to_string(edgesWithDriver) + " unresolved " + std::to_string(edgesUnresolved));
        for (const std::string& m : unexpected) emit("unmapped " + m);
        for (const Node& n : design.nodes) {
            const auto spans = map.SpansOf(n.subject);
            if (spans.empty()) continue;
            std::string slice;
            for (const auto& file : map.sources().files()) {
                if (file.norm != spans.front()->file) continue;
                slice = file.Escape(spans.front()->span);
                break;
            }
            emit("  " + n.id + " -> " + sigflow::sync::ToString(spans.front()->kind) + " \"" +
                 slice + "\"");
        }
        emit(unexpected.empty() ? "PASS" : "FAIL unmapped");
        return unexpected.empty();
    }

    static void RenderToFile(const wxString& in, const wxString& out, const std::string& view,
                             const std::string& moduleName = "", int selState = -1,
                             int selTrans = -1) {
        auto step = [](const char* what) {
            std::ofstream f((fs::temp_directory_path() / "rtlviewer-render.log").string(),
                            std::ios::app);
            f << what << "\n";
        };
        step(("enter view=" + view).c_str());
        std::string log;
        std::string kiss2;   // 由 SynthesizeToJson 放进本次独立临时目录
        const std::string text =
            SynthesizeToJson(in.ToStdString(), "", &log, view == "fsm", view == "techmap",
                             view == "fsm" ? &kiss2 : nullptr);
        step(text.empty() ? "synth FAILED" : "synth ok");
        if (text.empty()) {
            std::ofstream f((fs::temp_directory_path() / "rtlviewer-render.log").string(),
                            std::ios::app);
            f << log << "\n";
            return;
        }
        try {
            if (view == "fsm") {
                FsmModel fsm = ParseFsm(json::parse(text), in.ToStdString(), kiss2);
                step(fsm.valid ? "fsm parse ok" : "fsm NOT FOUND");
                if (!fsm.valid) return;
                double width = 0, height = 0;
                FsmExtent(fsm, width, height);     // positions the states + measures
                step("fsm layout ok");
                wxBitmap bmp(std::max(1, static_cast<int>(width)), std::max(1, static_cast<int>(height)), 24);
                wxMemoryDC dc(bmp);
                dc.SetBackground(wxBrush(kBg));
                dc.Clear();
                {
                    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
                    if (!gc) { step("no graphics context"); return; }
                    DrawFsm(gc.get(), fsm, wxString::FromUTF8("FSM: " + fsm.module), width, height,
                            selState, selTrans);
                }
                dc.SelectObject(wxNullBitmap);
                bmp.ConvertToImage().SaveFile(out, wxBITMAP_TYPE_PNG);
                step("saved");
                return;
            }

            Design design = BuildDesign(json::parse(text), moduleName, view == "techmap");
            step("parse ok");
            RankDesign(design);
            OrderColumns(design);
            MeasureAndPlace(design);
            RouteDesign(design);
            step("layout ok");

            const int w = static_cast<int>(design.width), h = static_cast<int>(design.height);
            wxBitmap bmp(w, h, 24);
            wxMemoryDC dc(bmp);
            dc.SetBackground(wxBrush(kBg));
            dc.Clear();
            {
                std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
                if (!gc) { step("no graphics context"); return; }
                DrawDesign(gc.get(), design, wxString::FromUTF8("RTL: " + design.name));
            }
            dc.SelectObject(wxNullBitmap);
            bmp.ConvertToImage().SaveFile(out, wxBITMAP_TYPE_PNG);
            step("saved");
        } catch (const std::exception& e) {
            std::ofstream f((fs::temp_directory_path() / "rtlviewer-render.log").string(),
                            std::ios::app);
            f << "EXCEPTION: " << e.what() << "\n";
        }
    }
};

wxIMPLEMENT_APP(App);

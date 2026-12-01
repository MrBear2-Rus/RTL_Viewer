// U6.1: multi-file buffers.  Every buffer participates in a frozen snapshot, editing a
// buffer afterwards cannot change a snapshot already taken, the encoding survives a save,
// and a file that changed on disk is reported instead of silently used.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u6_buffers.h"

using sigflow::graph_edit::BufferDiagnostics;
using sigflow::graph_edit::BufferText;
using sigflow::graph_edit::CompareBufferSetToDisk;
using sigflow::graph_edit::CreateBufferSet;
using sigflow::graph_edit::FreezeBufferSet;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::LoadBufferSet;
using sigflow::graph_edit::SaveBuffer;
using sigflow::graph_edit::SetBufferText;

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

bool Write(const fs::path& path, const std::string& bytes) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

const char* kMain = R"verilog(module top(input a, input b, output y);
  leaf u0 (.a(a), .b(b), .y(y));
endmodule
)verilog";

const char* kLeaf = R"verilog(module leaf(input a, input b, output y);
  assign y = a & b;
endmodule
)verilog";

}  // namespace

int main() {
    try {
        const fs::path root = fs::temp_directory_path() / "sigflow-u6-buffers";
        std::error_code ec;
        fs::remove_all(root, ec);
        const fs::path mainPath = root / "rtl" / "top.v";
        const fs::path leafPath = root / "rtl" / "leaf.v";
        const fs::path incPath = root / "rtl" / "defs.vh";
        Check(Write(mainPath, kMain) && Write(leafPath, kLeaf) &&
                  Write(incPath, "`define W 8\n"),
              "u6.1/buf: the project files are written");

        // (a) every file loads, and each buffer keeps its own text.
        {
            const Json set = LoadBufferSet({mainPath.string(), leafPath.string(),
                                            incPath.string()});
            Check(set.value("files", Json::array()).size() == 3,
                  "u6.1/buf: three buffers are loaded",
                  std::to_string(set["files"].size()));
            Check(!set.value("frozen", true), "u6.1/buf: a loaded set is not frozen");
            const Json text = BufferText(set, mainPath.string());
            Check(text.value("ok", false) &&
                      text.value("text", "").find("leaf u0") != std::string::npos,
                  "u6.1/buf: the buffer holds the file's text");
            Check(text.value("encoding", "") == "utf-8",
                  "u6.1/buf: the encoding is recorded");
            bool all_clean = true;
            for (const auto& entry : set["files"]) {
                if (entry.value("dirty", false)) all_clean = false;
            }
            Check(all_clean, "u6.1/buf: freshly loaded buffers are not dirty");
        }
        // (b) editing marks that buffer dirty and moves the set digest.
        {
            const Json set = LoadBufferSet({mainPath.string(), leafPath.string()});
            const std::string before = set.value("digest", "");
            const Json edited = SetBufferText(set, mainPath.string(),
                                              std::string(kMain) + "// edited\n");
            Check(edited.value("digest", "") != before,
                  "u6.1/buf: an edit moves the set digest");
            bool dirty = false;
            for (const auto& entry : edited["files"]) {
                if (entry.value("path", "") == mainPath.string() &&
                    entry.value("dirty", false)) {
                    dirty = true;
                }
            }
            Check(dirty, "u6.1/buf: the edited buffer is marked dirty");
            // Editing back to the saved text clears dirty again.
            const Json reverted = SetBufferText(edited, mainPath.string(), kMain);
            bool still_dirty = false;
            for (const auto& entry : reverted["files"]) {
                if (entry.value("path", "") == mainPath.string() &&
                    entry.value("dirty", false)) {
                    still_dirty = true;
                }
            }
            Check(!still_dirty,
                  "u6.1/buf: reverting the text clears dirty (it compares to disk)");
        }
        // (c) a frozen snapshot is a deep copy: later edits cannot reach it.
        {
            Json set = LoadBufferSet({mainPath.string(), leafPath.string()});
            const Json frozen = FreezeBufferSet(set);
            Check(frozen.value("frozen", false), "u6.1/buf: the snapshot is frozen");
            const std::string frozen_digest = frozen.value("digest", "");
            // Edit the live set afterwards.
            const Json edited = SetBufferText(set, mainPath.string(), "module other;\n");
            Check(edited.value("digest", "") != frozen_digest,
                  "u6.1/buf: the edit moves the live digest");
            Check(frozen.value("digest", "") == frozen_digest,
                  "u6.1/buf: the frozen snapshot keeps its own digest");
            // Every buffer is in the snapshot.
            bool all_present = true;
            for (const auto& path : {mainPath.string(), leafPath.string()}) {
                bool found = false;
                for (const auto& entry : frozen["files"]) {
                    if (entry.value("path", "") == path) found = true;
                }
                if (!found) all_present = false;
            }
            Check(all_present, "u6.1/buf: every buffer participates in the snapshot");
        }
        // (d) a snapshot taken while a buffer is dirty says which files are pending.
        {
            Json set = LoadBufferSet({mainPath.string(), leafPath.string()});
            set = SetBufferText(set, leafPath.string(), "module leaf;\nendmodule\n");
            const Json frozen = FreezeBufferSet(set);
            Check(frozen.value("counts", Json::object()).value("dirty", 0) == 1,
                  "u6.1/buf: the snapshot counts the dirty files",
                  frozen["counts"].dump());
            Check(frozen["dirty_files"].size() == 1 &&
                      frozen["dirty_files"][0].get<std::string>() == leafPath.string(),
                  "u6.1/buf: the snapshot names them");
        }
        // (e) a BOM survives a save.
        {
            const fs::path bomPath = root / "rtl" / "bom.v";
            Check(Write(bomPath, std::string("\xEF\xBB\xBF") + kLeaf),
                  "u6.1/buf: a BOM file is written");
            Json set = LoadBufferSet({bomPath.string()});
            Check(set["files"][0].value("encoding", "") == "utf-8-bom",
                  "u6.1/buf: the BOM encoding is detected",
                  set["files"][0].value("encoding", ""));
            set = SetBufferText(set, bomPath.string(), kLeaf);
            const Json saved = SaveBuffer(set, bomPath.string());
            Check(saved.value("ok", false), "u6.1/buf: the buffer saves",
                  saved.dump().substr(0, 160));
            const std::string bytes = Read(bomPath);
            Check(bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF,
                  "u6.1/buf: the saved file still starts with the BOM");
            Check(bytes.find("module leaf") != std::string::npos,
                  "u6.1/buf: the saved text is the buffered text");
        }
        // (f) an external edit is reported, with the path that changed.
        {
            Json set = LoadBufferSet({mainPath.string(), leafPath.string()});
            Check(CompareBufferSetToDisk(set).value("ok", false),
                  "u6.1/buf: an untouched set still matches the disk");
            Check(Write(leafPath, std::string(kLeaf) + "// changed outside\n"),
                  "u6.1/buf: the file is changed behind the editor's back");
            const Json compared = CompareBufferSetToDisk(set);
            Check(!compared.value("ok", true),
                  "u6.1/buf: the external edit is detected");
            Check(compared["changed"].size() == 1 &&
                      compared["changed"][0].value("path", "") == leafPath.string(),
                  "u6.1/buf: the changed path is named",
                  compared["changed"].dump());
            Check(compared.value("note", "").find("frozen snapshot") != std::string::npos,
                  "u6.1/buf: the answer says what to do (use the snapshot)");
            Check(Write(leafPath, kLeaf), "u6.1/buf: the file is restored");
        }
        // (g) a missing file is a buffer with a reason, not a silent empty one.
        {
            const Json set = LoadBufferSet({(root / "nope.v").string()});
            Check(set["files"][0].value("readable", true) == false,
                  "u6.1/buf: an unreadable file is marked unreadable");
            Check(set["files"][0].value("reason", "").find("cannot open") !=
                      std::string::npos,
                  "u6.1/buf: the reason is recorded");
        }
        // (h) diagnostics come from the same scanner the build uses.
        {
            Json set = LoadBufferSet({mainPath.string()});
            set = SetBufferText(set, mainPath.string(),
                                "module top(input a;\nendmodule\n");
            const Json report = BufferDiagnostics(set);
            Check(report.value("ok", false), "u6.1/buf: the diagnostics run",
                  report.dump().substr(0, 200));
            Check(report["files"].size() == 1,
                  "u6.1/buf: one file is reported");
        }
        // (i) an unknown path is refused by name.
        {
            const Json set = CreateBufferSet();
            Check(BufferText(set, "ghost.v")["refusal"].value("code", "") ==
                      "buffer.unknown_path",
                  "u6.1/buf: an unknown buffer is refused");
            Check(SaveBuffer(set, "ghost.v")["refusal"].value("code", "") ==
                      "buffer.unknown_path",
                  "u6.1/buf: saving an unknown buffer is refused");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u6_buffers_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u6_buffers_test passed\n");
    return 0;
}

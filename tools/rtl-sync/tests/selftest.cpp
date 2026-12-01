// rtl-sync 自检：不依赖 Yosys，覆盖 src 解析、字节列号、BOM 检测与区间夹取。
#include "source_map.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace sigflow::sync;

namespace {
int g_fail = 0;

void Check(bool ok, const char* what, const std::string& detail = std::string()) {
    if (ok) {
        std::printf("ok   %s\n", what);
        return;
    }
    ++g_fail;
    std::printf("FAIL %s%s%s\n", what, detail.empty() ? "" : "  <", detail.c_str());
}
} // namespace

int main() {
    // ---- SHA-256 已知向量
    Check(Sha256Hex(std::string("abc")) ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "sha256(abc)");
    Check(Sha256Hex(std::string("")) ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "sha256(empty)");

    // ---- src 解析
    auto locs = ParseSrcAttribute("probe.v:32.5-35.8");
    Check(locs.size() == 1 && locs[0].status == ParseStatus::Ok && locs[0].path == "probe.v" &&
              locs[0].first_line == 32 && locs[0].first_col == 5 && locs[0].last_line == 35 &&
              locs[0].last_col == 8,
          "parse simple span");

    locs = ParseSrcAttribute("C:\\dir\\a.v:1.1-2.3|C:\\dir\\a.v:0.0-0.0");
    Check(locs.size() == 2 && locs[0].status == ParseStatus::Ok &&
              locs[0].path == "C:\\dir\\a.v" && locs[1].status == ParseStatus::Sentinel,
          "parse windows path + strpool + sentinel");

    locs = ParseSrcAttribute("no-location-here");
    Check(locs.size() == 1 && locs[0].status == ParseStatus::BadFormat, "parse bad format");

    locs = ParseSrcAttribute("   ");
    Check(locs.size() == 1 && locs[0].status == ParseStatus::Empty, "parse empty");

    // ---- 字节列号：非 ASCII 行内，列号按字节（Yosys 实测 2.33-2.38 == "a & b"）
    std::string src = "module u(input a, b, output w);\n";
    src += "  /* ";
    src += "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB3\xA8\xE9\x87\x8A"; // 中文注释（12 字节）
    src += " */ assign w = a & b;\n";
    src += "endmodule\n";
    Snapshot snap = Snapshot::FromBytes("u.v", std::vector<uint8_t>(src.begin(), src.end()));
    Check(snap.LineCount() == 4, "line count by '\\n'",
          std::to_string(snap.LineCount()));

    SrcLoc loc;
    loc.path = "u.v";
    loc.first_line = 2;
    loc.first_col = 33;
    loc.last_line = 2;
    loc.last_col = 38;
    ParseStatus status = ParseStatus::Ok;
    Span span = snap.MakeSpan(loc, &status);
    Check(status == ParseStatus::Ok && snap.Slice(span) == "a & b",
          "byte-based columns on non-ascii line", snap.Slice(span));
    Check(snap.LocateLineCol(2, 33) == span.start, "line/col -> offset roundtrip");

    SrcLoc wide = loc;
    wide.last_col = 999;
    span = snap.MakeSpan(wide, &status);
    Check(status == ParseStatus::OutOfBounds, "out-of-range column is clamped and reported");

    SrcLoc sentinel;
    sentinel.path = "u.v";
    sentinel.status = ParseStatus::Sentinel;
    span = snap.MakeSpan(sentinel, &status);
    Check(status == ParseStatus::Sentinel && span.empty(), "sentinel yields no span");

    // ---- BOM 检测（前端会直接拒收，见 README）
    std::vector<uint8_t> bom = {0xEF, 0xBB, 0xBF, 'm', 'o', 'd'};
    Snapshot bom_snap = Snapshot::FromBytes("b.v", bom);
    Check(bom_snap.bom == 3, "utf-8 bom detected");

    // ---- map JSON 还原的 Snapshot 只有 lines、没有 bytes：行边界查询不得越界
    Snapshot lines_only = Snapshot::FromBytes("u.v", std::vector<uint8_t>(src.begin(), src.end()));
    lines_only.bytes.clear();
    Check(lines_only.LineEnd(2) > lines_only.LineStart(2),
          "lines without bytes: LineEnd stays in range",
          std::to_string(lines_only.LineEnd(2)));
    Check(lines_only.LocateLineCol(2, 33) != UINT32_MAX,
          "lines without bytes: line/col still resolves");

    // ---- 末尾换行 / 空文件边界
    Snapshot empty = Snapshot::FromBytes("e.v", {});
    Check(empty.LineCount() == 1 && empty.size() == 0, "empty file has one empty line");

    std::printf("\n%s (%d failure%s)\n", g_fail == 0 ? "PASSED" : "FAILED", g_fail,
                g_fail == 1 ? "" : "s");
    return g_fail == 0 ? 0 : 1;
}

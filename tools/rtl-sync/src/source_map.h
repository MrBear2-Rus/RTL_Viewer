// rtl-sync — 图码同步的源范围索引（第一片：JSON-only，S0/S1 地基）
//
// 设计约束：
//  * 不依赖 Yosys 组件，不链接引擎；输入就是 write_json 的网表 + 源文件快照。
//  * 坐标系是**字节**：Yosys 的列号按字节计数（见 docs/engineering/graph-code-sync-plan.md §2）。
//  * 行只按 '\n' 切分，与 frontends/verilog 的行计数一致（'\r' 只作行内字节）。
//  * 一切不可靠结果显式返回状态，不静默取"最近邻"。
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::sync {

struct Span {
    uint32_t start = 0;
    uint32_t end = 0;
    bool empty() const { return end <= start; }
    uint32_t length() const { return end > start ? end - start : 0; }
};

enum class ObjKind { Module, Port, Wire, Cell };
enum class EntryKind {
    ModuleHeader,
    PortDecl,
    NetDecl,
    Instance,
    Expression,
    AlwaysBlock,
    ScopeinfoCell,
    ScopeinfoModule,
    Unknown
};

// `src` 单个 token 的解析结果。Yosys 格式：file:l.c-l.c
enum class ParseStatus { Ok, Empty, Sentinel, BadFormat, NoLine, OutOfBounds };

const char* ToString(ObjKind kind);
const char* ToString(EntryKind kind);
const char* ToString(ParseStatus status);

struct SrcLoc {
    std::string path;
    uint32_t first_line = 0, first_col = 0, last_line = 0, last_col = 0;
    ParseStatus status = ParseStatus::Ok;
};

// 把 `src` 属性拆成多条（Yosys 的 strpool 用 '|' 连接，见 kernel/rtlil.cc:690-716）。
std::vector<SrcLoc> ParseSrcAttribute(const std::string& raw);

// SHA-256（小写十六进制）。快照与网表的身份都用它。
std::string Sha256Hex(const void* data, size_t size);
inline std::string Sha256Hex(const std::string& text) {
    return Sha256Hex(text.data(), text.size());
}

struct Snapshot {
    std::string path;   // 命令行给的路径（进入 map 的坐标名）
    std::string norm;   // 规范化路径（比较用）
    std::string sha256; // 内容哈希
    std::vector<uint8_t> bytes;
    std::vector<uint32_t> lines; // 每个行首的字节偏移，lines[0] == 0
    uint32_t bom = 0;            // BOM 字节数（0/3）

    size_t size() const { return bytes.size(); }
    uint32_t LineCount() const { return static_cast<uint32_t>(lines.size()); }

    static Snapshot Load(const std::string& path, std::string* err);
    static Snapshot FromBytes(const std::string& name, std::vector<uint8_t> data);

    uint32_t LineStart(uint32_t line) const;  // 1-based；越界返回 0
    uint32_t LineEnd(uint32_t line) const;    // 行内容结束（不含 '\n'）
    uint32_t LocateLineCol(uint32_t line, uint32_t col) const; // 1-based，失败返回 UINT32_MAX
    Span MakeSpan(const SrcLoc& loc, ParseStatus* status) const; // 越界会被 clamp 并置 OutOfBounds
    std::string Slice(const Span& span) const;
    std::string Escape(const Span& span) const; // 单行化，便于终端/JSON 展示
};

struct Subject {
    std::string module;  // 所属模块（JSON 里的模块名）
    ObjKind kind = ObjKind::Cell;
    std::string name;    // JSON 原名（可能含 $paramod 转义）
    std::string hdlname; // 可读名（模块的 hdlname / scopeinfo 的 module 属性）
    int msb = 0, lsb = 0;

    std::string key() const; // "module|kind|name"，稳定身份
};

struct Entry {
    Subject subject;
    Span span;
    EntryKind kind = EntryKind::Unknown;
    std::string provenance; // cell_src / module_src / wire_src / port_wire_src / scopeinfo_*
    std::string file;       // 该 span 所在源文件（SourceSet 的规范化键）
    bool coarse = false;    // true = span 只到"块"级（如 always）
    bool ambiguous = false; // 同一 subject 有多个 span
};

struct Diagnostic {
    std::string subject;
    std::string object;
    std::string reason; // no_src / generated / sentinel / bad_format / out_of_bounds / no_line / path_mismatch
    std::string detail;
};

/// 位级归属：一个 bit 可以没有驱动、是常量、或被多个对象驱动（多驱动不覆盖）。
struct BitOwner {
    Subject subject;
    std::string pin;
    int index = 0;
};

struct BitInfo {
    std::string kind = "undriven"; // wire / const / undriven
    std::string constant;          // kind == const 时为 "0" / "1" / "x" / "z"
    std::vector<BitOwner> owners;
};

struct Stats {
    int modules = 0, cells = 0, nets = 0, ports = 0;
    int with_src = 0, no_src = 0, generated = 0, sentinel = 0, bad_format = 0,
        out_of_bounds = 0, path_mismatch = 0;
    int coarse = 0, ambiguous = 0, entries = 0;
    int bits = 0, multi_driver_bits = 0, const_bits = 0, undriven_bits = 0;
};

/// 模块的实例位置：同一模块被实例化多次时会有多个路径（不取第一个）。
struct ModuleLocation {
    std::string name;
    std::string hdlname;
    std::vector<std::string> paths; // "probe/u_cnt_a"
    bool ambiguous = false;         // 多个实例路径
    bool truncated = false;         // 超过路径上限，未穷举
};

struct BuildOptions {
    std::string stage = "rtl"; // rtl / techmap / flat（仅记录）
    bool strip_bom = false;
    bool emit_bits = true;     // false = 跳过位级索引（大设计可用）
    int bit_budget = 20000;    // emit_bits 且预估 bit 数超预算时自动跳过
    std::string producer;      // 例如 netlist 的 creator
    std::string passes;        // 例如 "hierarchy,proc,opt"
    std::string top;           // 显式顶层（可空）
};

/// 多文件源集合：map 的 span 偏移都以"某个文件"为坐标系。
class SourceSet {
public:
    void Add(Snapshot snap);
    const Snapshot* Find(const std::string& path) const;
    const Snapshot* Primary() const { return files_.empty() ? nullptr : &files_.front(); }
    const std::vector<Snapshot>& files() const { return files_; }
    bool empty() const { return files_.empty(); }

private:
    std::vector<Snapshot> files_;
};

/// 源集合的内容签名（排序后拼接 norm+sha256），用于失效判断。
std::string SignatureOf(const SourceSet& sources);

class SourceMap {
public:
    // netlist_json：write_json 的原文；sources：参与索引的源文件集合。
    static SourceMap Build(const std::string& netlist_json, const SourceSet& sources,
                           const BuildOptions& opt, std::string* err);
    static SourceMap Build(const std::string& netlist_json, const Snapshot& snap,
                           const BuildOptions& opt, std::string* err);

    // Same as the text overload, but the caller hands over the already parsed
    // write_json document: BuildGraph parses the netlist once and passes it on
    // instead of making this builder parse the same megabytes again. The text is
    // still required, because the source map's identity digests the netlist.
    static SourceMap Build(const nlohmann::json& design, const std::string& netlist_json,
                           const SourceSet& sources, const BuildOptions& opt,
                           std::string* err = nullptr);

    static SourceMap FromJson(const std::string& text, std::string* err);

    std::vector<const Entry*> SpansOf(const std::string& subject_key) const;
    std::vector<const Entry*> LocateAt(uint32_t offset) const;
    /// 指定文件内的反向查询（多文件时必须用这个）。
    std::vector<const Entry*> LocateAt(uint32_t offset, const std::string& file) const;

    /// 位级归属（P3）：bit key = `module#<JSON 里的 bit>`；JSON 的 bit 编号是**按模块**
    /// 各自分配的，跨模块不能直接比较（实测：子模块 `cnt` 与父模块 `cnt_a` 都编号 5..8）。
    const std::map<std::string, BitInfo>& bits() const { return bits_; }
    const std::map<std::string, std::vector<std::string>>& net_bits() const { return net_bits_; }
    const std::map<std::string, ModuleLocation>& modules() const { return modules_; }
    std::vector<const BitOwner*> OwnersOf(const std::string& bit_key) const;
    /// net 的 bit 列表；module 为空时跨模块收集（键为 `module#net`）。
    std::vector<std::string> BitsOfNet(const std::string& net,
                                       const std::string& module = std::string()) const;

    const std::vector<Entry>& entries() const { return entries_; }
    const std::vector<Diagnostic>& diagnostics() const { return diagnostics_; }
    const Stats& stats() const { return stats_; }
    const Snapshot& snapshot() const { return primary_; }
    const SourceSet& sources() const { return sources_; }
    const std::string& mapping_id() const { return mapping_id_; }
    bool bits_auto_skipped() const { return bits_auto_skipped_; }
    const BuildOptions& options() const { return opt_; }
    const std::string& netlist_sha256() const { return netlist_sha_; }

    std::string ToJson() const;

private:
    SourceSet sources_;
    Snapshot primary_;          // sources_.Primary() 的副本（单文件接口兼容）
    bool bits_auto_skipped_ = false;
    BuildOptions opt_;
    std::string netlist_sha_;
    std::string mapping_id_;
    std::vector<Entry> entries_;
    std::vector<Diagnostic> diagnostics_;
    Stats stats_;
    std::map<std::string, BitInfo> bits_;
    std::map<std::string, std::vector<std::string>> net_bits_;
    std::map<std::string, ModuleLocation> modules_;
    std::vector<uint32_t> order_;   // entries_ 下标，按 span.start 升序
    std::vector<uint32_t> max_end_; // order_ 前缀最大 end
    std::unordered_map<std::string, std::vector<uint32_t>> by_subject_; // subject.key() -> 升序 entries_ 下标

    void AddObject(const Subject& subject, const std::string& raw_src,
                   EntryKind kind, const std::string& provenance, const std::string& object);
    void Finalize();
};

// 规范化路径：统一分隔符、去 ./、转绝对、Windows 下大小写不敏感比较用。
std::string NormalizePath(const std::string& path);
bool SamePath(const std::string& a, const std::string& b);

} // namespace sigflow::sync

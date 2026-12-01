#include "source_map.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <tuple>

#include <nlohmann/json.hpp>

namespace sigflow::sync {
namespace {

using nlohmann::json;

// ---------------------------------------------------------------- SHA-256
struct Sha256Ctx {
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    uint8_t buf[64]{};
    size_t buf_len = 0;
    uint64_t total = 0;

    static uint32_t rotr(uint32_t x, int r) { return (x >> r) | (x << (32 - r)); }

    void Block(const uint8_t* p) {
        static const uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
            0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
            0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
            0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
            0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
            0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
                   (uint32_t)p[4 * i + 2] << 8 | (uint32_t)p[4 * i + 3];
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    void Update(const uint8_t* p, size_t n) {
        total += n;
        while (n > 0) {
            size_t take = std::min(n, sizeof(buf) - buf_len);
            std::memcpy(buf + buf_len, p, take);
            buf_len += take;
            p += take;
            n -= take;
            if (buf_len == sizeof(buf)) {
                Block(buf);
                buf_len = 0;
            }
        }
    }

    std::string Hex() {
        uint64_t bits = total * 8;
        uint8_t pad = 0x80;
        Update(&pad, 1);
        uint8_t zero = 0;
        while (buf_len != 56) Update(&zero, 1);
        uint8_t len[8];
        for (int i = 0; i < 8; ++i) len[i] = (uint8_t)(bits >> (56 - 8 * i));
        Update(len, 8);

        static const char* hex = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (int i = 0; i < 8; ++i) {
            for (int s = 28; s >= 0; s -= 4) out.push_back(hex[(h[i] >> s) & 0xF]);
        }
        return out;
    }
};

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

bool ParseDigits(const std::string& s, size_t& i, uint32_t& v) {
    size_t start = i;
    v = 0;
    while (i < s.size() && std::isdigit((unsigned char)s[i])) {
        v = v * 10 + (uint32_t)(s[i] - '0');
        ++i;
    }
    return i > start;
}

const char* ObjKindName(ObjKind kind) {
    switch (kind) {
        case ObjKind::Module: return "module";
        case ObjKind::Port: return "port";
        case ObjKind::Wire: return "wire";
        case ObjKind::Cell: return "cell";
    }
    return "?";
}

int KindRank(EntryKind kind) {
    switch (kind) {
        case EntryKind::Expression: return 0;
        case EntryKind::Instance: return 1;
        case EntryKind::NetDecl: return 2;
        case EntryKind::PortDecl: return 3;
        case EntryKind::AlwaysBlock: return 4;
        case EntryKind::ScopeinfoCell: return 5;
        case EntryKind::ScopeinfoModule: return 6;
        case EntryKind::ModuleHeader: return 7;
        case EntryKind::Unknown: return 8;
    }
    return 8;
}

bool StartsWith(const std::string& s, const char* prefix) {
    size_t n = std::strlen(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

EntryKind ClassifyCell(const std::string& type) {
    // 这些 cell 由 proc 生成，src 继承整个 always 块（proc_dff.cc:85/98/120）→ 块级。
    if (StartsWith(type, "$dff") || StartsWith(type, "$adff") || StartsWith(type, "$sdff") ||
        StartsWith(type, "$dlatch") || type == "$latch" || type == "$sr" ||
        StartsWith(type, "$ff") || StartsWith(type, "$aldff")) {
        return EntryKind::AlwaysBlock;
    }
    return EntryKind::Expression;
}

/// `$` 前缀是 Yosys 内部名约定（json.cc 用它决定 hide_name）。没有 src 的内部对象
/// 归为 generated，detail 尽量指出是哪个 pass 造的：
///   `$auto$opt_dff.cc:195:make_patterns_logic$28` → `opt_dff.cc:195`
///   `$procmux$12_Y`                             → `procmux`
bool LooksGenerated(const std::string& name, std::string* detail) {
    if (!StartsWith(name, "$")) return false;
    if (StartsWith(name, "$auto$")) {
        const size_t end = name.find('$', 6);
        if (detail)
            *detail = name.substr(6, end == std::string::npos ? std::string::npos : end - 6);
        return true;
    }
    const size_t second = name.find('$', 1);
    if (detail) {
        *detail = second == std::string::npos ? std::string("internal")
                                              : name.substr(1, second - 1);
    }
    return true;
}

} // namespace

std::string Sha256Hex(const void* data, size_t size) {
    Sha256Ctx ctx;
    ctx.Update(static_cast<const uint8_t*>(data), size);
    return ctx.Hex();
}

const char* ToString(ObjKind kind) { return ObjKindName(kind); }

const char* ToString(EntryKind kind) {
    switch (kind) {
        case EntryKind::ModuleHeader: return "ModuleHeader";
        case EntryKind::PortDecl: return "PortDecl";
        case EntryKind::NetDecl: return "NetDecl";
        case EntryKind::Instance: return "Instance";
        case EntryKind::Expression: return "Expression";
        case EntryKind::AlwaysBlock: return "AlwaysBlock";
        case EntryKind::ScopeinfoCell: return "ScopeinfoCell";
        case EntryKind::ScopeinfoModule: return "ScopeinfoModule";
        case EntryKind::Unknown: return "Unknown";
    }
    return "Unknown";
}

const char* ToString(ParseStatus status) {
    switch (status) {
        case ParseStatus::Ok: return "ok";
        case ParseStatus::Empty: return "empty";
        case ParseStatus::Sentinel: return "sentinel";
        case ParseStatus::BadFormat: return "bad_format";
        case ParseStatus::NoLine: return "no_line";
        case ParseStatus::OutOfBounds: return "out_of_bounds";
    }
    return "?";
}

std::string Subject::key() const {
    return module + "|" + ObjKindName(kind) + "|" + name;
}

// ---------------------------------------------------------------- path
std::string NormalizePath(const std::string& path) {
    if (path.empty()) return path;
    std::error_code ec;
    std::filesystem::path p(path);
    std::filesystem::path abs = std::filesystem::absolute(p, ec);
    if (ec) abs = p;
    std::string s = abs.lexically_normal().generic_string();
#ifdef _WIN32
    for (auto& ch : s) ch = (char)std::tolower((unsigned char)ch);
#endif
    return s;
}

bool SamePath(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return false;
    return NormalizePath(a) == NormalizePath(b);
}

// ---------------------------------------------------------------- src parsing
std::vector<SrcLoc> ParseSrcAttribute(const std::string& raw) {
    std::vector<SrcLoc> out;
    if (Trim(raw).empty()) {
        SrcLoc loc;
        loc.status = ParseStatus::Empty;
        out.push_back(loc);
        return out;
    }
    size_t begin = 0;
    while (begin <= raw.size()) {
        size_t bar = raw.find('|', begin);
        std::string token = Trim(raw.substr(begin, bar == std::string::npos ? std::string::npos
                                                                           : bar - begin));
        if (!token.empty()) {
            SrcLoc loc;
            size_t colon = token.rfind(':');
            if (colon == std::string::npos) {
                loc.path = token;
                loc.status = ParseStatus::BadFormat;
                out.push_back(loc);
            } else {
                std::string suffix = token.substr(colon + 1);
                size_t i = 0;
                bool ok = true;
                ok = ok && ParseDigits(suffix, i, loc.first_line);
                ok = ok && i < suffix.size() && suffix[i] == '.';
                if (ok) ++i;
                ok = ok && ParseDigits(suffix, i, loc.first_col);
                ok = ok && i < suffix.size() && suffix[i] == '-';
                if (ok) ++i;
                ok = ok && ParseDigits(suffix, i, loc.last_line);
                ok = ok && i < suffix.size() && suffix[i] == '.';
                if (ok) ++i;
                ok = ok && ParseDigits(suffix, i, loc.last_col);
                ok = ok && i == suffix.size();
                loc.path = token.substr(0, colon);
                if (!ok) {
                    loc.status = ParseStatus::BadFormat;
                } else if (loc.first_line == 0 || loc.first_col == 0 ||
                           loc.last_line == 0 || loc.last_col == 0) {
                    // Yosys 对"无位置"的对象写 0.0-0.0（实测 $procmux）。
                    loc.status = ParseStatus::Sentinel;
                } else {
                    loc.status = ParseStatus::Ok;
                }
                out.push_back(loc);
            }
        }
        if (bar == std::string::npos) break;
        begin = bar + 1;
    }
    if (out.empty()) {
        SrcLoc loc;
        loc.status = ParseStatus::Empty;
        out.push_back(loc);
    }
    return out;
}

// ---------------------------------------------------------------- snapshot
Snapshot Snapshot::FromBytes(const std::string& name, std::vector<uint8_t> data) {
    Snapshot snap;
    snap.path = name;
    snap.norm = NormalizePath(name);
    snap.bytes = std::move(data);
    snap.sha256 = Sha256Hex(snap.bytes.data(), snap.bytes.size());
    if (snap.bytes.size() >= 3 && snap.bytes[0] == 0xEF && snap.bytes[1] == 0xBB &&
        snap.bytes[2] == 0xBF) {
        snap.bom = 3;
    }
    // 只按 '\n' 切行：与 frontends/verilog 的行计数一致（'\r' 仅是行内字节）。
    snap.lines.push_back(0);
    for (size_t i = 0; i < snap.bytes.size(); ++i) {
        if (snap.bytes[i] == '\n') snap.lines.push_back((uint32_t)(i + 1));
    }
    return snap;
}

Snapshot Snapshot::Load(const std::string& path, std::string* err) {
    std::ifstream in;
    try {
        in.open(std::filesystem::u8path(path), std::ios::binary);
    } catch (...) {
    }
    if (!in) {
        in.open(path, std::ios::binary);
    }
    if (!in) {
        if (err) *err = "cannot open source file: " + path;
        return Snapshot();
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    return FromBytes(path, std::move(data));
}

uint32_t Snapshot::LineStart(uint32_t line) const {
    if (line < 1 || line > lines.size()) return 0;
    return lines[line - 1];
}

uint32_t Snapshot::LineEnd(uint32_t line) const {
    if (line < 1 || line > lines.size()) return 0;
    uint32_t start = lines[line - 1];
    uint32_t limit = (line < lines.size()) ? lines[line] : (uint32_t)bytes.size();
    // 由 map JSON 还原的 Snapshot 只有 lines、没有 bytes：此时不能解引用 bytes。
    if (limit > start && limit <= bytes.size() && bytes[limit - 1] == '\n') return limit - 1;
    return limit;
}

uint32_t Snapshot::LocateLineCol(uint32_t line, uint32_t col) const {
    if (line < 1 || line > lines.size() || col < 1) return UINT32_MAX;
    uint32_t start = LineStart(line) + (col - 1);
    // The Verilog frontend consumes a UTF-8 BOM as a transport prefix, so its
    // first-line columns start at the first HDL byte. Keep spans in original
    // snapshot coordinates by restoring the prefix only on line one.
    if (line == 1) start += bom;
    uint32_t end = LineEnd(line);
    if (start > end) return UINT32_MAX;
    return start;
}

Span Snapshot::MakeSpan(const SrcLoc& loc, ParseStatus* status) const {
    Span span;
    if (status) *status = ParseStatus::Ok;
    if (loc.status != ParseStatus::Ok) {
        if (status) *status = loc.status;
        return span;
    }
    if (loc.first_line > lines.size() || loc.last_line > lines.size() ||
        loc.last_line < loc.first_line || loc.first_col < 1 || loc.last_col < 1) {
        if (status) *status = ParseStatus::NoLine;
        return span;
    }
    uint32_t start = LineStart(loc.first_line) + (loc.first_col - 1);
    uint32_t end = LineStart(loc.last_line) + (loc.last_col - 1);
    // Source spans remain byte offsets into the untouched file buffer even
    // when the frontend was fed a BOM-stripped view of that file.
    if (loc.first_line == 1) start += bom;
    if (loc.last_line == 1) end += bom;
    bool clamped = false;
    uint32_t first_end = LineEnd(loc.first_line);
    uint32_t last_end = LineEnd(loc.last_line);
    if (start > first_end) { start = first_end; clamped = true; }
    if (end > last_end) { end = last_end; clamped = true; }
    if (end < start) { end = start; clamped = true; }
    if (start > bytes.size()) { start = (uint32_t)bytes.size(); clamped = true; }
    if (end > bytes.size()) { end = (uint32_t)bytes.size(); clamped = true; }
    span.start = start;
    span.end = end;
    if (clamped && status) *status = ParseStatus::OutOfBounds;
    return span;
}

std::string Snapshot::Slice(const Span& span) const {
    if (span.start >= bytes.size()) return std::string();
    uint32_t end = std::min<uint32_t>(span.end, (uint32_t)bytes.size());
    return std::string(bytes.begin() + span.start, bytes.begin() + end);
}

std::string Snapshot::Escape(const Span& span) const {
    std::string s = Slice(span);
    std::string out;
    out.reserve(s.size() + 8);
    for (char ch : s) {
        switch (ch) {
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            default: out.push_back(ch);
        }
    }
    const size_t kMax = 160;
    if (out.size() > kMax) out = out.substr(0, kMax) + "…";
    return out;
}

// ---------------------------------------------------------------- build
// ---------------------------------------------------------------- source set
void SourceSet::Add(Snapshot snap) {
    for (const auto& existing : files_) {
        if (existing.norm == snap.norm) return;   // 同一文件只保留一份
    }
    files_.push_back(std::move(snap));
}

const Snapshot* SourceSet::Find(const std::string& path) const {
    for (const auto& file : files_) {
        if (SamePath(file.path, path)) return &file;
    }
    return nullptr;
}

std::string SignatureOf(const SourceSet& sources) {
    std::vector<std::string> parts;
    parts.reserve(sources.files().size());
    for (const auto& file : sources.files()) parts.push_back(file.norm + ":" + file.sha256);
    std::sort(parts.begin(), parts.end());
    std::string joined;
    for (const auto& part : parts) joined += part + "\n";
    return Sha256Hex(joined);
}

namespace {
int EstimateBits(const nlohmann::json& design) {
    int count = 0;
    if (!design.contains("modules") || !design["modules"].is_object()) return 0;
    for (auto mit = design["modules"].begin(); mit != design["modules"].end(); ++mit) {
        const auto& mod = mit.value();
        if (mod.contains("netnames") && mod["netnames"].is_object())
            for (auto nit = mod["netnames"].begin(); nit != mod["netnames"].end(); ++nit)
                count += static_cast<int>(nit.value().value("bits", nlohmann::json::array()).size());
        if (mod.contains("ports") && mod["ports"].is_object())
            for (auto pit = mod["ports"].begin(); pit != mod["ports"].end(); ++pit)
                count += static_cast<int>(pit.value().value("bits", nlohmann::json::array()).size());
        if (mod.contains("cells") && mod["cells"].is_object())
            for (auto cit = mod["cells"].begin(); cit != mod["cells"].end(); ++cit) {
                const auto& cell = cit.value();
                if (!cell.contains("connections") || !cell["connections"].is_object()) continue;
                for (auto conn = cell["connections"].begin(); conn != cell["connections"].end(); ++conn)
                    count += static_cast<int>(conn.value().size());
            }
    }
    return count;
}
} // namespace

SourceMap SourceMap::Build(const std::string& netlist_json, const Snapshot& snap,
                           const BuildOptions& opt, std::string* err) {
    SourceSet set;
    set.Add(snap);
    return Build(netlist_json, set, opt, err);
}

SourceMap SourceMap::Build(const std::string& netlist_json, const SourceSet& sources,
                           const BuildOptions& opt, std::string* err) {
    // A failed parse stays a failure, reported by the shared body below.
    return Build(json::parse(netlist_json, nullptr, false), netlist_json, sources, opt, err);
}

SourceMap SourceMap::Build(const nlohmann::json& design, const std::string& netlist_json,
                           const SourceSet& sources, const BuildOptions& opt, std::string* err) {
    SourceMap map;
    map.sources_ = sources;
    if (const Snapshot* primary = sources.Primary()) map.primary_ = *primary;
    map.opt_ = opt;
    map.netlist_sha_ = Sha256Hex(netlist_json.data(), netlist_json.size());
    map.mapping_id_ = Sha256Hex(map.netlist_sha_ + "|" + SignatureOf(sources) + "|" +
                                opt.producer + "|" + opt.passes + "|" + opt.top + "|" +
                                opt.stage);

    if (sources.empty()) {
        if (err) *err = "no source files provided";
        return SourceMap();
    }
    for (const auto& file : sources.files()) {
        if (file.bom != 0 && !opt.strip_bom) {
            if (err) {
                *err = "source starts with a UTF-8 BOM (offset " + std::to_string(file.bom) +
                       "): " + file.path +
                       "; the Verilog frontend does not accept it — strip the BOM first";
            }
            return SourceMap();
        }
    }

    if (design.is_discarded() || !design.is_object() || !design.contains("modules") ||
        !design.at("modules").is_object()) {
        if (err) *err = "netlist is not a write_json document (missing modules{})";
        return SourceMap();
    }

    // 大设计：即使调用方没显式 --no-bits，超过预算也自动跳过位级索引并留痕。
    bool emit_bits = opt.emit_bits;
    if (emit_bits && opt.bit_budget > 0) {
        const int estimate = EstimateBits(design);
        if (estimate > opt.bit_budget) {
            emit_bits = false;
            map.bits_auto_skipped_ = true;
            map.diagnostics_.push_back(
                {"-", "design", "bits_skipped",
                 "estimated " + std::to_string(estimate) + " bits > budget " +
                     std::to_string(opt.bit_budget)});
        }
    }

    const json& modules = design["modules"];
    // 实例关系（含 flatten 检查点里的 $scopeinfo），用于推导模块的实例路径。
    std::set<std::tuple<std::string, std::string, std::string>> edges;
    for (auto mit = modules.begin(); mit != modules.end(); ++mit) {
        const std::string module_name = mit.key();
        const json& mod = mit.value();
        if (!mod.is_object()) continue;
        ++map.stats_.modules;

        json mod_attrs = mod.contains("attributes") && mod["attributes"].is_object()
                             ? mod["attributes"]
                             : json::object();
        Subject mod_subject;
        mod_subject.module = module_name;
        mod_subject.kind = ObjKind::Module;
        mod_subject.name = module_name;
        mod_subject.hdlname = mod_attrs.value("hdlname", "");
        ModuleLocation& location = map.modules_[module_name];
        location.name = module_name;
        location.hdlname = mod_subject.hdlname;
        if (mod_attrs.contains("src") && mod_attrs["src"].is_string()) {
            map.AddObject(mod_subject, mod_attrs["src"].get<std::string>(),
                          EntryKind::ModuleHeader, "module_src", "module " + module_name);
        } else {
            ++map.stats_.no_src;
            map.diagnostics_.push_back({mod_subject.key(), "module " + module_name, "no_src", ""});
        }

        // netnames 先建，端口按同名 net 取 src。
        std::map<std::string, std::string> net_src;
        if (mod.contains("netnames") && mod["netnames"].is_object()) {
            const json& nets = mod["netnames"];
            for (auto nit = nets.begin(); nit != nets.end(); ++nit) {
                ++map.stats_.nets;
                const json& net = nit.value();
                json attrs = net.contains("attributes") && net["attributes"].is_object()
                                 ? net["attributes"]
                                 : json::object();
                Subject s;
                s.module = module_name;
                s.kind = ObjKind::Wire;
                s.name = nit.key();
                s.hdlname = attrs.value("hdlname", "");
                // 位级索引：net → bits（键为 `module#net`，bit 键为 `module#bit`）
                if (emit_bits && net.contains("bits") && net["bits"].is_array()) {
                    std::vector<std::string>& keys = map.net_bits_[module_name + "#" + nit.key()];
                    for (const auto& b : net["bits"]) {
                        const std::string key = module_name + "#" + b.dump();
                        keys.push_back(key);
                        map.bits_[key];   // 先占位，默认 undriven
                    }
                }
                if (attrs.contains("src") && attrs["src"].is_string()) {
                    const std::string raw = attrs["src"].get<std::string>();
                    net_src[nit.key()] = raw;
                    map.AddObject(s, raw, EntryKind::NetDecl, "wire_src", "net " + nit.key());
                } else {
                    // 与 cell 同理：pass 造的网线（$auto$opt_dff.cc:…:make_patterns_logic$N）
                    // 同样没有 src，归为 generated 而不是 no_src。
                    std::string pass;
                    if (LooksGenerated(nit.key(), &pass)) {
                        ++map.stats_.generated;
                        map.diagnostics_.push_back(
                            {s.key(), "net " + nit.key(), "generated", pass});
                    } else {
                        ++map.stats_.no_src;
                        map.diagnostics_.push_back({s.key(), "net " + nit.key(), "no_src", ""});
                    }
                }
            }
        }

        if (mod.contains("ports") && mod["ports"].is_object()) {
            const json& ports = mod["ports"];
            for (auto pit = ports.begin(); pit != ports.end(); ++pit) {
                ++map.stats_.ports;
                Subject s;
                s.module = module_name;
                s.kind = ObjKind::Port;
                s.name = pit.key();
                auto found = net_src.find(pit.key());
                if (found != net_src.end()) {
                    map.AddObject(s, found->second, EntryKind::PortDecl, "port_wire_src",
                                  "port " + pit.key());
                } else {
                    ++map.stats_.no_src;
                    map.diagnostics_.push_back({s.key(), "port " + pit.key(), "no_src",
                                                "port has no matching netname"});
                }
            }
        }

        if (mod.contains("cells") && mod["cells"].is_object()) {
            const json& cells = mod["cells"];
            for (auto cit = cells.begin(); cit != cells.end(); ++cit) {
                ++map.stats_.cells;
                const json& cell = cit.value();
                const std::string type = cell.value("type", "");
                json attrs = cell.contains("attributes") && cell["attributes"].is_object()
                                 ? cell["attributes"]
                                 : json::object();

                if (type == "$scopeinfo") {
                    // flatten 生成的跨层来源（flatten.cc:254-280）。
                    if (attrs.contains("cell_src") && attrs["cell_src"].is_string()) {
                        Subject s;
                        s.module = module_name;
                        s.kind = ObjKind::Cell;
                        s.name = cit.key();
                        s.hdlname = attrs.value("module", "");
                        map.AddObject(s, attrs["cell_src"].get<std::string>(),
                                      EntryKind::ScopeinfoCell, "scopeinfo_cell_src",
                                      "scopeinfo " + cit.key());
                    }
                    if (attrs.contains("module_src") && attrs["module_src"].is_string()) {
                        Subject s;
                        s.module = module_name;
                        s.kind = ObjKind::Module;
                        s.name = attrs.value("module", cit.key());
                        map.AddObject(s, attrs["module_src"].get<std::string>(),
                                      EntryKind::ScopeinfoModule, "scopeinfo_module_src",
                                      "scopeinfo module " + s.name);
                    }
                    // 拍平后只剩 $scopeinfo：它同时给出"被展开模块"的实例位置。
                    if (attrs.contains("module") && attrs["module"].is_string()) {
                        const std::string child = attrs.value("module", "");
                        if (!child.empty()) edges.insert({module_name, child, cit.key()});
                    }
                    continue;
                }

                Subject s;
                s.module = module_name;
                s.kind = ObjKind::Cell;
                s.name = cit.key();
                s.hdlname = attrs.value("hdlname", "");
                const bool is_instance = modules.contains(type);
                if (is_instance) edges.insert({module_name, type, cit.key()});
                const EntryKind kind =
                    is_instance ? EntryKind::Instance : ClassifyCell(type);
                if (attrs.contains("src") && attrs["src"].is_string()) {
                    map.AddObject(s, attrs["src"].get<std::string>(), kind, "cell_src",
                                  "cell " + cit.key());
                } else {
                    // opt_dff / ff 之类 pass 会造出没有 src 的单元：显式归为 generated，
                    // 不用父对象或邻居猜位置（P3）。
                    std::string pass;
                    if (LooksGenerated(cit.key(), &pass)) {
                        ++map.stats_.generated;
                        map.diagnostics_.push_back(
                            {s.key(), "cell " + cit.key(), "generated", pass});
                    } else {
                        ++map.stats_.no_src;
                        map.diagnostics_.push_back({s.key(), "cell " + cit.key(), "no_src",
                                                    "type=" + type});
                    }
                }
            }
        }

        // ---- 位级归属：输出端口/单元驱动哪些 bit（多驱动保留候选，不覆盖）
        if (emit_bits && mod.contains("cells") && mod["cells"].is_object()) {
            const json& cells = mod["cells"];
            for (auto cit = cells.begin(); cit != cells.end(); ++cit) {
                const json& cell = cit.value();
                const std::string type = cell.value("type", "");
                if (type == "$scopeinfo") continue;
                if (!cell.contains("connections") || !cell["connections"].is_object()) continue;
                json dirs = cell.value("port_directions", json::object());
                Subject s;
                s.module = module_name;
                s.kind = ObjKind::Cell;
                s.name = cit.key();
                if (cell.contains("attributes") && cell["attributes"].is_object())
                    s.hdlname = cell["attributes"].value("hdlname", "");
                for (auto pit = cell["connections"].begin(); pit != cell["connections"].end();
                     ++pit) {
                    const std::string dir = dirs.value(pit.key(), "");
                    const json& bits = pit.value();
                    for (size_t i = 0; i < bits.size(); ++i) {
                        const std::string key = module_name + "#" + bits[i].dump();
                        // 常量位（"0"/"1"/"x"/"z"）也要进索引，哪怕它只作为输入出现。
                        if (bits[i].is_string()) {
                            map.bits_[key];
                            continue;
                        }
                        if (dir == "input") continue;
                        BitInfo& info = map.bits_[key];
                        BitOwner owner;
                        owner.subject = s;
                        owner.pin = pit.key();
                        owner.index = static_cast<int>(i);
                        info.owners.push_back(owner);
                    }
                }
            }
        }
        if (emit_bits && mod.contains("ports") && mod["ports"].is_object()) {
            const json& ports = mod["ports"];
            for (auto pit = ports.begin(); pit != ports.end(); ++pit) {
                const std::string dir = pit.value().value("direction", "input");
                // 模块内视角：输入端口是边界驱动源；输出端口是汇（由内部 cell 驱动），
                // 不能算 owner，否则每个输出位都会被误判成 multi-driver。
                if (dir == "output") continue;
                Subject s;
                s.module = module_name;
                s.kind = ObjKind::Port;
                s.name = pit.key();
                const json& bits = pit.value().value("bits", json::array());
                for (size_t i = 0; i < bits.size(); ++i) {
                    BitInfo& info = map.bits_[module_name + "#" + bits[i].dump()];
                    BitOwner owner;
                    owner.subject = s;
                    owner.pin = pit.key();
                    owner.index = static_cast<int>(i);
                    info.owners.push_back(owner);
                }
            }
        }
    }

    // ---- bit 分类：常量 / 未驱动 / 单驱动 / 多驱动
    if (emit_bits) {
        for (auto& kv : map.bits_) {
            BitInfo& info = kv.second;
            const std::string& key = kv.first;
            const size_t hash = key.rfind('#');
            const std::string bit = hash == std::string::npos ? key : key.substr(hash + 1);
            if (!bit.empty() && bit[0] == '"') {
                info.kind = "const";
                info.constant = bit.size() >= 2 ? bit.substr(1, 1) : std::string();
                ++map.stats_.const_bits;
            } else if (info.owners.empty()) {
                info.kind = "undriven";
                ++map.stats_.undriven_bits;
            } else {
                info.kind = "wire";
                if (info.owners.size() > 1) ++map.stats_.multi_driver_bits;
            }
        }
        map.stats_.bits = static_cast<int>(map.bits_.size());
    }

    // ---- 模块实例路径：从"没有父实例"的模块向下按 `parent/cell` 拼接。
    // 同一模块被实例化多次 → 多条路径并存（ambiguous），**不取第一条**。
    {
        std::map<std::string, std::vector<std::pair<std::string, std::string>>> children;
        for (const auto& edge : edges) {
            children[std::get<0>(edge)].emplace_back(std::get<1>(edge), std::get<2>(edge));
        }

        const size_t kMaxPaths = 16;
        const int kMaxDepth = 32;
        size_t walkBudget = 20000;

        std::vector<std::string> roots;
        for (const auto& kv : map.modules_) {
            bool has_parent = false;
            for (const auto& edge : edges)
                if (std::get<1>(edge) == kv.first) { has_parent = true; break; }
            if (!has_parent) roots.push_back(kv.first);
        }
        if (roots.empty())  // 全设计成环：各自起算，由 depth 上限兜底
            for (const auto& kv : map.modules_) roots.push_back(kv.first);

        std::function<void(const std::string&, const std::string&, int)> walk =
            [&](const std::string& module, const std::string& path, int depth) {
                if (walkBudget == 0) return;
                --walkBudget;
                ModuleLocation& location = map.modules_[module];
                bool known = false;
                for (const auto& existing : location.paths)
                    if (existing == path) known = true;
                if (!known) {
                    if (location.paths.size() >= kMaxPaths) {
                        location.truncated = true;
                        return;
                    }
                    location.paths.push_back(path);
                }
                if (depth >= kMaxDepth) {
                    location.truncated = true;
                    return;
                }
                auto found = children.find(module);
                if (found == children.end()) return;
                for (const auto& child : found->second)
                    walk(child.first, path + "/" + child.second, depth + 1);
            };
        for (const auto& root : roots) walk(root, root, 0);
        for (auto& kv : map.modules_) {
            if (kv.second.paths.empty()) kv.second.paths.push_back(kv.first);
            kv.second.ambiguous = kv.second.paths.size() > 1;
        }
    }

    map.Finalize();
    return map;
}

void SourceMap::AddObject(const Subject& subject, const std::string& raw_src,
                          EntryKind kind, const std::string& provenance,
                          const std::string& object) {
    if (Trim(raw_src).empty()) {
        ++stats_.no_src;
        diagnostics_.push_back({subject.key(), object, "no_src", "empty src attribute"});
        return;
    }
    bool added = false;
    for (const SrcLoc& loc : ParseSrcAttribute(raw_src)) {
        switch (loc.status) {
            case ParseStatus::Empty:
                ++stats_.no_src;
                diagnostics_.push_back({subject.key(), object, "no_src", "empty token"});
                continue;
            case ParseStatus::Sentinel:
                ++stats_.sentinel;
                diagnostics_.push_back({subject.key(), object, "sentinel", "0.0-0.0"});
                continue;
            case ParseStatus::BadFormat:
                ++stats_.bad_format;
                diagnostics_.push_back({subject.key(), object, "bad_format", raw_src});
                continue;
            case ParseStatus::NoLine:
            case ParseStatus::OutOfBounds:
            case ParseStatus::Ok:
                break;
        }
        const Snapshot* file = sources_.Find(loc.path);
        if (file == nullptr) {
            ++stats_.path_mismatch;
            diagnostics_.push_back({subject.key(), object, "path_mismatch", loc.path});
            continue;
        }
        ParseStatus status = ParseStatus::Ok;
        const Span span = file->MakeSpan(loc, &status);
        if (status == ParseStatus::NoLine) {
            ++stats_.bad_format;
            diagnostics_.push_back({subject.key(), object, "no_line", raw_src});
            continue;
        }
        if (status == ParseStatus::OutOfBounds) {
            ++stats_.out_of_bounds;
            diagnostics_.push_back({subject.key(), object, "out_of_bounds", raw_src});
        }
        Entry entry;
        entry.subject = subject;
        entry.span = span;
        entry.kind = kind;
        entry.provenance = provenance;
        entry.file = file->norm;
        entry.coarse = (kind == EntryKind::AlwaysBlock);
        entries_.push_back(entry);
        added = true;
    }
    if (added) ++stats_.with_src;
}

void SourceMap::Finalize() {
    order_.clear();
    order_.resize(entries_.size());
    for (uint32_t i = 0; i < entries_.size(); ++i) order_[i] = i;
    std::sort(order_.begin(), order_.end(), [&](uint32_t a, uint32_t b) {
        if (entries_[a].span.start != entries_[b].span.start)
            return entries_[a].span.start < entries_[b].span.start;
        if (entries_[a].span.end != entries_[b].span.end)
            return entries_[a].span.end < entries_[b].span.end;
        return entries_[a].subject.key() < entries_[b].subject.key();
    });
    max_end_.resize(order_.size());
    uint32_t running = 0;
    for (size_t i = 0; i < order_.size(); ++i) {
        running = std::max(running, entries_[order_[i]].span.end);
        max_end_[i] = running;
    }

    // 同一 subject 有多个 span → 全部标 ambiguous（保留候选集，不取第一个）。
    // 同时按 order_（已按 span.start, span.end 升序）构建 by_subject_ 哈希索引，使 SpansOf() 达到 O(1)。
    for (auto& e : entries_) e.ambiguous = false;
    by_subject_.clear();
    by_subject_.reserve(entries_.size());
    for (uint32_t idx : order_) {
        by_subject_[entries_[idx].subject.key()].push_back(idx);
    }
    stats_.ambiguous = 0;
    for (const auto& kv : by_subject_) {
        if (kv.second.size() > 1) {
            ++stats_.ambiguous;
            for (uint32_t idx : kv.second) {
                entries_[idx].ambiguous = true;
            }
        }
    }

    stats_.entries = (int)entries_.size();
    stats_.coarse = 0;
    for (const auto& e : entries_) {
        if (e.coarse) ++stats_.coarse;
    }
}

std::vector<const Entry*> SourceMap::SpansOf(const std::string& subject_key) const {
    std::vector<const Entry*> out;
    const auto it = by_subject_.find(subject_key);
    if (it == by_subject_.end()) return out;
    out.reserve(it->second.size());
    for (uint32_t idx : it->second) {
        out.push_back(&entries_[idx]);
    }
    return out;
}

std::vector<const Entry*> SourceMap::LocateAt(uint32_t offset) const {
    std::vector<const Entry*> out;
    if (order_.empty()) return out;
    auto it = std::upper_bound(order_.begin(), order_.end(), offset,
                               [&](uint32_t value, uint32_t index) {
                                   return value < entries_[index].span.start;
                               });
    size_t i = (size_t)(it - order_.begin());
    while (i > 0) {
        --i;
        if (max_end_[i] <= offset) break; // 前缀最大值单调 → 再往前不可能覆盖 offset
        const Entry& e = entries_[order_[i]];
        if (e.span.start <= offset && offset < e.span.end) out.push_back(&e);
    }
    std::sort(out.begin(), out.end(), [](const Entry* a, const Entry* b) {
        const uint32_t la = a->span.length(), lb = b->span.length();
        if (la != lb) return la < lb;                       // 最内层优先
        const int ra = KindRank(a->kind), rb = KindRank(b->kind);
        if (ra != rb) return ra < rb;
        return a->subject.key() < b->subject.key();
    });
    return out;
}

std::vector<const Entry*> SourceMap::LocateAt(uint32_t offset,
                                              const std::string& file) const {
    std::vector<const Entry*> out;
    for (const Entry* entry : LocateAt(offset)) {
        if (file.empty() || entry->file == file) out.push_back(entry);
    }
    return out;
}

std::vector<const BitOwner*> SourceMap::OwnersOf(const std::string& bit_key) const {
    std::vector<const BitOwner*> out;
    auto it = bits_.find(bit_key);
    if (it == bits_.end()) return out;
    for (const auto& owner : it->second.owners) out.push_back(&owner);
    return out;
}

std::vector<std::string> SourceMap::BitsOfNet(const std::string& net,
                                              const std::string& module) const {
    if (!module.empty()) {
        auto it = net_bits_.find(module + "#" + net);
        if (it != net_bits_.end()) return it->second;
        return std::vector<std::string>();
    }
    std::vector<std::string> out;
    const std::string suffix = "#" + net;
    for (const auto& kv : net_bits_) {
        if (kv.first.size() >= suffix.size() &&
            kv.first.compare(kv.first.size() - suffix.size(), suffix.size(), suffix) == 0) {
            out.insert(out.end(), kv.second.begin(), kv.second.end());
        }
    }
    return out;
}

// ---------------------------------------------------------------- json
std::string SourceMap::ToJson() const {
    json j;
    j["schema"] = "sigflow.sourcemap/3";
    j["stage"] = opt_.stage;
    j["netlist_sha256"] = netlist_sha_;
    j["mapping_id"] = mapping_id_;
    j["bits_auto_skipped"] = bits_auto_skipped_;
    // 单文件兼容字段（主源），多文件以 sources[] 为准
    j["source"] = {{"path", primary_.path},
                   {"norm", primary_.norm},
                   {"sha256", primary_.sha256},
                   {"bytes", primary_.bytes.size()},
                   {"bom", primary_.bom},
                   {"lines", primary_.LineCount()}};
    json sources = json::array();
    for (const auto& file : sources_.files()) {
        sources.push_back({{"path", file.path},
                           {"norm", file.norm},
                           {"sha256", file.sha256},
                           {"bytes", file.bytes.size()},
                           {"bom", file.bom},
                           {"lines", file.LineCount()}});
    }
    j["sources"] = std::move(sources);
    j["stats"] = {{"modules", stats_.modules}, {"cells", stats_.cells},
                  {"nets", stats_.nets},       {"ports", stats_.ports},
                  {"with_src", stats_.with_src}, {"no_src", stats_.no_src},
                  {"generated", stats_.generated},
                  {"sentinel", stats_.sentinel}, {"bad_format", stats_.bad_format},
                  {"out_of_bounds", stats_.out_of_bounds},
                  {"path_mismatch", stats_.path_mismatch},
                  {"coarse", stats_.coarse},   {"ambiguous", stats_.ambiguous},
                  {"entries", stats_.entries},
                  {"bits", stats_.bits},
                  {"multi_driver_bits", stats_.multi_driver_bits},
                  {"const_bits", stats_.const_bits},
                  {"undriven_bits", stats_.undriven_bits}};
    j["lines"] = primary_.lines;
    json entries = json::array();
    for (const auto& e : entries_) {
        entries.push_back({{"start", e.span.start},
                           {"end", e.span.end},
                           {"file", e.file},
                           {"kind", ToString(e.kind)},
                           {"prov", e.provenance},
                           {"coarse", e.coarse},
                           {"ambiguous", e.ambiguous},
                           {"subject", {{"module", e.subject.module},
                                        {"kind", ToString(e.subject.kind)},
                                        {"name", e.subject.name},
                                        {"hdlname", e.subject.hdlname},
                                        {"msb", e.subject.msb},
                                        {"lsb", e.subject.lsb}}}});
    }
    j["entries"] = std::move(entries);
    json diags = json::array();
    for (const auto& d : diagnostics_) {
        diags.push_back({{"subject", d.subject}, {"object", d.object},
                         {"reason", d.reason}, {"detail", d.detail}});
    }
    json bits = json::object();
    for (const auto& kv : bits_) {
        const BitInfo& info = kv.second;
        json item = {{"kind", info.kind}};
        if (!info.constant.empty()) item["constant"] = info.constant;
        json owners = json::array();
        for (const auto& owner : info.owners) {
            owners.push_back({{"module", owner.subject.module},
                              {"object_kind", ToString(owner.subject.kind)},
                              {"name", owner.subject.name},
                              {"hdlname", owner.subject.hdlname},
                              {"pin", owner.pin},
                              {"index", owner.index}});
        }
        item["owners"] = std::move(owners);
        bits[kv.first] = std::move(item);
    }
    j["bits"] = std::move(bits);

    json nets = json::object();
    for (const auto& kv : net_bits_) nets[kv.first] = kv.second;
    j["nets"] = std::move(nets);
    j["emit_bits"] = opt_.emit_bits;

    json module_info = json::object();
    for (const auto& kv : modules_) {
        json item;
        item["hdlname"] = kv.second.hdlname;
        item["paths"] = kv.second.paths;
        item["ambiguous"] = kv.second.ambiguous;
        item["truncated"] = kv.second.truncated;
        module_info[kv.first] = std::move(item);
    }
    j["module_info"] = std::move(module_info);

    j["diagnostics"] = std::move(diags);
    return j.dump(1, ' ');
}

SourceMap SourceMap::FromJson(const std::string& text, std::string* err) {
    SourceMap map;
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("entries")) {
        if (err) *err = "not a sigflow.sourcemap document (expected schema /1 or /2)";
        return SourceMap();
    }
    map.opt_.stage = j.value("stage", std::string("rtl"));
    map.netlist_sha_ = j.value("netlist_sha256", std::string());
    Snapshot primary;
    if (j.contains("source") && j["source"].is_object()) {
        const json& src = j["source"];
        primary.path = src.value("path", std::string());
        primary.norm = src.value("norm", std::string());
        primary.sha256 = src.value("sha256", std::string());
        primary.bom = src.value("bom", 0u);
        if (primary.norm.empty()) primary.norm = NormalizePath(primary.path);
        if (j.contains("lines") && j["lines"].is_array())
            for (const auto& v : j["lines"]) primary.lines.push_back(v.get<uint32_t>());
        map.sources_.Add(primary);
    }
    if (j.contains("sources") && j["sources"].is_array()) {
        for (const auto& s : j["sources"]) {
            Snapshot file;
            file.path = s.value("path", std::string());
            file.norm = s.value("norm", std::string());
            file.sha256 = s.value("sha256", std::string());
            file.bom = s.value("bom", 0u);
            if (file.norm.empty()) file.norm = NormalizePath(file.path);
            map.sources_.Add(file);
        }
    }
    if (const Snapshot* first = map.sources_.Primary()) map.primary_ = *first;
    map.mapping_id_ = j.value("mapping_id", std::string());
    map.bits_auto_skipped_ = j.value("bits_auto_skipped", false);
    if (j.contains("stats") && j["stats"].is_object()) {
        const json& s = j["stats"];
        map.stats_.modules = s.value("modules", 0);
        map.stats_.cells = s.value("cells", 0);
        map.stats_.nets = s.value("nets", 0);
        map.stats_.ports = s.value("ports", 0);
        map.stats_.with_src = s.value("with_src", 0);
        map.stats_.no_src = s.value("no_src", 0);
        map.stats_.generated = s.value("generated", 0);
        map.stats_.sentinel = s.value("sentinel", 0);
        map.stats_.bad_format = s.value("bad_format", 0);
        map.stats_.out_of_bounds = s.value("out_of_bounds", 0);
        map.stats_.path_mismatch = s.value("path_mismatch", 0);
        map.stats_.bits = s.value("bits", 0);
        map.stats_.multi_driver_bits = s.value("multi_driver_bits", 0);
        map.stats_.const_bits = s.value("const_bits", 0);
        map.stats_.undriven_bits = s.value("undriven_bits", 0);
    }
    if (j.contains("bits") && j["bits"].is_object()) {
        for (auto bit = j["bits"].begin(); bit != j["bits"].end(); ++bit) {
            BitInfo info;
            info.kind = bit.value().value("kind", std::string("undriven"));
            info.constant = bit.value().value("constant", std::string());
            if (bit.value().contains("owners") && bit.value()["owners"].is_array()) {
                for (const auto& o : bit.value()["owners"]) {
                    BitOwner owner;
                    owner.subject.module = o.value("module", std::string());
                    owner.subject.name = o.value("name", std::string());
                    owner.subject.hdlname = o.value("hdlname", std::string());
                    const std::string ok = o.value("object_kind", std::string("cell"));
                    owner.subject.kind = ObjKind::Cell;
                    for (ObjKind k : {ObjKind::Module, ObjKind::Port, ObjKind::Wire, ObjKind::Cell})
                        if (ok == ToString(k)) owner.subject.kind = k;
                    owner.pin = o.value("pin", std::string());
                    owner.index = o.value("index", 0);
                    info.owners.push_back(std::move(owner));
                }
            }
            map.bits_[bit.key()] = std::move(info);
        }
    }
    if (j.contains("nets") && j["nets"].is_object()) {
        for (auto net = j["nets"].begin(); net != j["nets"].end(); ++net) {
            std::vector<std::string> keys;
            if (net.value().is_array())
                for (const auto& v : net.value()) keys.push_back(v.get<std::string>());
            map.net_bits_[net.key()] = std::move(keys);
        }
    }
    map.opt_.emit_bits = j.value("emit_bits", true);
    if (j.contains("module_info") && j["module_info"].is_object()) {
        for (auto mod = j["module_info"].begin(); mod != j["module_info"].end(); ++mod) {
            ModuleLocation location;
            location.name = mod.key();
            location.hdlname = mod.value().value("hdlname", std::string());
            location.ambiguous = mod.value().value("ambiguous", false);
            location.truncated = mod.value().value("truncated", false);
            if (mod.value().contains("paths") && mod.value()["paths"].is_array())
                for (const auto& p : mod.value()["paths"])
                    location.paths.push_back(p.get<std::string>());
            map.modules_[mod.key()] = std::move(location);
        }
    }
    for (const auto& e : j["entries"]) {
        Entry entry;
        entry.span.start = e.value("start", 0u);
        entry.span.end = e.value("end", 0u);
        entry.file = e.value("file", map.primary_.norm);
        entry.provenance = e.value("prov", std::string());
        entry.coarse = e.value("coarse", false);
        const std::string kind = e.value("kind", std::string("Unknown"));
        entry.kind = EntryKind::Unknown;
        for (EntryKind k : {EntryKind::ModuleHeader, EntryKind::PortDecl, EntryKind::NetDecl,
                            EntryKind::Instance, EntryKind::Expression, EntryKind::AlwaysBlock,
                            EntryKind::ScopeinfoCell, EntryKind::ScopeinfoModule}) {
            if (kind == ToString(k)) entry.kind = k;
        }
        if (e.contains("subject") && e["subject"].is_object()) {
            const json& s = e["subject"];
            entry.subject.module = s.value("module", std::string());
            entry.subject.name = s.value("name", std::string());
            entry.subject.hdlname = s.value("hdlname", std::string());
            entry.subject.msb = s.value("msb", 0);
            entry.subject.lsb = s.value("lsb", 0);
            const std::string ok = s.value("kind", std::string("cell"));
            entry.subject.kind = ObjKind::Cell;
            for (ObjKind k : {ObjKind::Module, ObjKind::Port, ObjKind::Wire, ObjKind::Cell}) {
                if (ok == ToString(k)) entry.subject.kind = k;
            }
        }
        map.entries_.push_back(entry);
    }
    for (const auto& d : j.value("diagnostics", json::array())) {
        Diagnostic diag;
        diag.subject = d.value("subject", std::string());
        diag.object = d.value("object", std::string());
        diag.reason = d.value("reason", std::string());
        diag.detail = d.value("detail", std::string());
        map.diagnostics_.push_back(diag);
    }
    map.Finalize();
    return map;
}

} // namespace sigflow::sync
